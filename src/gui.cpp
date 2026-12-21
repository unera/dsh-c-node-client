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
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Text_Display.H>
#include <FL/fl_ask.H>
#include <FL/Enumerations.H>

extern "C" {
#include "arena.h"
#include "config.h"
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

static bool refresh_status_label() {
  string answer, err;
  long st = 0;
  if (!ctl_request("GET", "/api/status", "", &st, answer, err) || st != 200) {
    g_status->value("демон: не запущен (control API недоступен)");
    return false;
  }
  arena_t a;
  if (!arena_init_plain(&a, 65536)) { g_status->value("демон: ответ получен"); return false; }
  const char *perr = NULL;
  jval_t *v = json_parse(&a, answer.c_str(), &perr);
  if (!v) { arena_destroy(&a); g_status->value("демон: не разобран ответ"); return false; }
  const char *ver = json_str(json_obj_get(v, "version"), "?");
  int pid = json_num(json_obj_get(v, "pid"), 0);
  const char *srv = json_str(json_obj_get(v, "server"), "-");
  bool online = json_bool(json_obj_get(v, "wsConnected"), 0) != 0;
  int announced = json_bool(json_obj_get(v, "announced"), 0);
  int node = json_num(json_obj_get(v, "nodeId"), 0);
  int epoch = json_num(json_obj_get(v, "epoch"), 0);
  string s = sfmt("демон: запущен pid=%d, c-dshnc %s · сервер %s · %s", pid, ver, srv,
                  online ? "online" : (announced ? "websocket offline" : "не подключён"));
  if (node) s += sfmt(" · node=%d", node);
  s += sfmt(" · epoch=%d", epoch);
  g_status->value(s.c_str());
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
  Fl_Input *name = NULL, *workdir = NULL, *arena_file = NULL;
  Fl_Output *server = NULL, *id = NULL;
  Fl_Hold_Browser *roots = NULL;
  Fl_Choice *maxc = NULL, *basec = NULL, *approver = NULL;
  Fl_Input *approver_node = NULL;
  Fl_Input *arena_bytes = NULL, *max_conc = NULL, *ping = NULL, *ping_factor = NULL;
  Fl_Input *sig_int = NULL, *sig_term = NULL;
  Fl_Check_Button *builtin = NULL;
  Fl_Button *ext_test_btn = NULL;
  Fl_Input *ext_cmd = NULL, *ttl = NULL;
  Fl_Check_Button *autostart = NULL;
  Fl_Output *autostart_info = NULL;
  Fl_Output *msg = NULL;
  vector<string> roots_model;
} g_ui;

static void set_msg(const string &text) {
  if (g_ui.msg) g_ui.msg->value(text.c_str());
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

/* ── autostart (per-OS) ──────────────────────────────────────────────── */

#if !defined(_WIN32) && !defined(__APPLE__)
static string linux_unit_name() {
  string dir = string(g_cfg.home);
  string u1 = dir + "/.dshnc-none";
  (void)u1;
  const char *home = getenv("HOME");
  string user_units = string(home ? home : ".") + "/.config/systemd/user/";
  struct stat st;
  if (stat((user_units + "dshnc.service").c_str(), &st) == 0) return "dshnc.service";
  if (stat((user_units + "c-dshnc.service").c_str(), &st) == 0) return "c-dshnc.service";
  return "c-dshnc.service";
}

static bool run_quiet(const string &cmd) {
  int rc = system((cmd + " >/dev/null 2>&1").c_str());
  return rc == 0;
}

static bool autostart_enabled() {
  string unit = linux_unit_name();
  return run_quiet("systemctl --user is-enabled " + unit);
}

static bool autostart_apply(bool enable, string &err) {
  string unit = linux_unit_name();
  const char *home = getenv("HOME");
  string dir = string(home ? home : ".") + "/.config/systemd/user";
  string path = dir + "/" + unit;
  if (enable) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
      mkdirs(dir);
      string bin = sibling_bin("c-dshnc");
      /* if the gui was installed as c-dshnc-gui.c? keep the derived path */
      string text = "[Unit]\n"
                    "Description=c-dshnc node client\n"
                    "After=network.target\n\n"
                    "[Service]\n"
                    "ExecStart=" + bin + "\n"
                    "Restart=always\n"
                    "RestartSec=5\n\n"
                    "[Install]\n"
                    "WantedBy=default.target\n";
      if (!write_file_mode(path, text, 0600)) { err = "не удалось записать " + path; return false; }
    }
    if (!run_quiet("systemctl --user daemon-reload")) { err = "systemctl --user daemon-reload не сработал"; return false; }
    if (!run_quiet("systemctl --user enable " + unit)) { err = "systemctl --user enable не сработал"; return false; }
  } else {
    run_quiet("systemctl --user disable " + unit);
  }
  return true;
}
#elif defined(__APPLE__)
static const char *kMacLabel = "ru.uvw.c-dshnc";
static string mac_plist_path() {
  const char *home = getenv("HOME");
  return string(home ? home : ".") + "/Library/LaunchAgents/" + kMacLabel + ".plist";
}
static bool autostart_enabled() {
  return system(("launchctl print gui/$(id -u)/" + string(kMacLabel) + " >/dev/null 2>&1").c_str()) == 0;
}
static bool autostart_apply(bool enable, string &err) {
  string path = mac_plist_path();
  if (enable) {
    string dir = path.substr(0, path.find_last_of('/'));
    mkdirs(dir);
    string bin = sibling_bin("c-dshnc");
    string text = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
      "<plist version=\"1.0\"><dict>\n"
      "  <key>Label</key><string>" + string(kMacLabel) + "</string>\n"
      "  <key>ProgramArguments</key><array><string>" + bin + "</string></array>\n"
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
static bool autostart_enabled() {
  HKEY k;
  if (RegOpenKeyExA(HKEY_CURRENT_USER, kWinRunKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
  bool yes = RegQueryValueExA(k, kWinValue, NULL, NULL, NULL, NULL) == ERROR_SUCCESS;
  RegCloseKey(k);
  return yes;
}
static bool autostart_apply(bool enable, string &err) {
  HKEY k;
  if (RegCreateKeyExA(HKEY_CURRENT_USER, kWinRunKey, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL) != ERROR_SUCCESS) {
    err = "не удалось открыть ключ автозапуска Windows";
    return false;
  }
  bool ok;
  if (enable) {
    string cmd = "\"" + sibling_bin("c-dshnc") + "\"";
    ok = RegSetValueExA(k, kWinValue, 0, REG_SZ, (const BYTE *)cmd.c_str(), (DWORD)(cmd.size() + 1)) == ERROR_SUCCESS;
  } else {
    ok = RegDeleteValueA(k, kWinValue) == ERROR_SUCCESS;
  }
  RegCloseKey(k);
  if (!ok) err = "не удалось изменить ключ автозапуска";
  return ok;
}
#endif

static void update_autostart_label() {
  bool on = autostart_enabled();
  g_ui.autostart->value(on ? 1 : 0);
#if !defined(_WIN32) && !defined(__APPLE__)
  string info = "systemd --user · " + linux_unit_name() +
                " · " + (on ? "включён" : "выключен");
#elif defined(__APPLE__)
  string info = "LaunchAgent · " + mac_plist_path() + " · " + (on ? "включён" : "выключен");
#else
  string info = "HKCU\\...\\Run · " + string(kWinValue) + " · " + (on ? "включён" : "выключен");
#endif
  g_ui.autostart_info->value(info.c_str());
}

/* ── approval dialog ─────────────────────────────────────────────────── */

struct ApproveCtx {
  Fl_Window *win = NULL;
  int decision = 1; /* 1 = deny */
  int remaining = 0;
  Fl_Box *countdown = NULL;
  bool timed_out = false;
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

static void approve_allow_cb(Fl_Widget *, void *ud) { approve_done((ApproveCtx *)ud, 1); }
static void approve_deny_cb(Fl_Widget *, void *ud) { approve_done((ApproveCtx *)ud, 0); }
static void approve_close_cb(Fl_Widget *, void *ud) { approve_done((ApproveCtx *)ud, 0); }

static int run_approve_dialog(const string &payload, int ttl_override) {
  string prompt, details, title = "Запрос разрешения", mode, id, session, for_name, about;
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
      }
      arena_destroy(&a);
    }
  }
  if (!have_json) prompt = payload;
  if (prompt.empty()) prompt = "(текст запроса не задан)";
  details += sfmt("режим: %s\n", mode.empty() ? "?" : mode.c_str());
  if (!id.empty()) details += sfmt("id: %s\n", id.c_str());
  if (!session.empty()) details += sfmt("сессия: %s\n", session.c_str());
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

  ApproveCtx ctx;
  ctx.remaining = ttl;
  int W = 620, H = 460;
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

  Fl_Box countdown(20, 370, 220, 24, "");
  ctx.countdown = &countdown;
  if (ttl > 0) {
    char buf[64];
    snprintf(buf, sizeof(buf), "осталось %d с", ttl);
    countdown.copy_label(buf);
  }

  Fl_Button deny(20, 406, 130, 36, "Отклонить");
  Fl_Button allow(W - 170, 406, 150, 36, "Разрешить");
  allow.callback(approve_allow_cb, &ctx);
  deny.callback(approve_deny_cb, &ctx);
  allow.shortcut(FL_Enter);
  deny.shortcut(FL_Escape);
  win.end();
  win.set_modal();
  win.show();
  if (ttl > 0) Fl::add_timeout(1.0, approve_timer, &ctx);
  while (win.shown()) Fl::wait(0.2);
  Fl::remove_timeout(approve_timer, &ctx);
  return ctx.decision;
}

/* ── settings: read into widgets and save back ───────────────────────── */

static void choice_set(Fl_Choice *c, const char *v) {
  if (!c) return;
  for (int i = 0; i < c->size(); i++) {
    if (c->text(i) && strcmp(c->text(i), v) == 0) { c->value(i); return; }
  }
  if (c->size() > 0) c->value(0);
}

static void fill_settings() {
  g_ui.name->value(g_cfg.name);
  g_ui.server->value(g_cfg.server[0] ? g_cfg.server : "(не задан)");
  g_ui.id->value(g_cfg.id[0] ? g_cfg.id : "(не задан)");
  g_ui.workdir->value(g_cfg.workdir);
  g_ui.roots_model.clear();
  for (int i = 0; i < g_cfg.root_count; i++) g_ui.roots_model.push_back(g_cfg.roots[i]);
  roots_sync();
  choice_set(g_ui.maxc, g_cfg.max[0] ? g_cfg.max : "rw");
  choice_set(g_ui.basec, g_cfg.base[0] ? g_cfg.base : "rw");
  choice_set(g_ui.approver, g_cfg.approver[0] ? g_cfg.approver : "none");
  g_ui.approver_node->value(g_cfg.approver_node_id ? sfmt("%ld", g_cfg.approver_node_id).c_str() : "");
  g_ui.arena_bytes->value(sfmt("%d", g_cfg.arena_bytes).c_str());
  g_ui.arena_file->value(g_cfg.arena_file);
  g_ui.max_conc->value(sfmt("%d", g_cfg.max_concurrent).c_str());
  g_ui.ping->value(sfmt("%d", g_cfg.ping_interval).c_str());
  g_ui.ping_factor->value(sfmt("%d", g_cfg.max_ping_interval_factor).c_str());
  g_ui.sig_int->value(sfmt("%g", g_cfg.sigint_timeout).c_str());
  g_ui.sig_term->value(sfmt("%g", g_cfg.sigterm_timeout).c_str());
  bool builtin = g_cfg.approval_command[0] && strcmp(g_cfg.approval_command, "builtin") == 0;
  g_ui.builtin->value(builtin ? 1 : 0);
  g_ui.ext_cmd->value(builtin ? "" : g_cfg.approval_command);
  if (builtin) { g_ui.ext_cmd->deactivate(); if (g_ui.ext_test_btn) g_ui.ext_test_btn->deactivate(); }
  else { g_ui.ext_cmd->activate(); if (g_ui.ext_test_btn) g_ui.ext_test_btn->activate(); }
  g_ui.ttl->value(sfmt("%d", g_cfg.approval_ttl_seconds).c_str());
  update_autostart_label();
}

static bool save_settings() {
  string text;
  read_file(g_cfg.config_path, text);
  vector<string> lines = text.empty() ? vector<string>() : split_lines(text);
  while (!lines.empty() && lines.back().empty()) lines.pop_back();

  yaml_set_scalar(lines, "name", yaml_quote(g_ui.name->value()));
  yaml_set_scalar(lines, "workdir", yaml_quote(g_ui.workdir->value()));
  yaml_set_roots(lines, g_ui.roots_model);
  yaml_set_scalar(lines, "max", yaml_quote(g_ui.maxc->text() ? g_ui.maxc->text() : "rw"));
  yaml_set_scalar(lines, "base", yaml_quote(g_ui.basec->text() ? g_ui.basec->text() : "rw"));
  yaml_set_scalar(lines, "approver", yaml_quote(g_ui.approver->text() ? g_ui.approver->text() : "none"));
  const char *an = g_ui.approver_node->value();
  if (an && *an) yaml_set_scalar(lines, "approverNodeId", an);
  yaml_set_scalar(lines, "maxConcurrent", g_ui.max_conc->value());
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

  bool builtin = g_ui.builtin->value() != 0;
  vector<string> p;
  p.push_back("ask"); p.push_back("local"); p.push_back("enabled");
  yaml_set_path(lines, p, builtin ? "true" : "false", 0, lines.size(), 0);
  if (builtin) {
    p.clear(); p.push_back("ask"); p.push_back("local"); p.push_back("tool"); p.push_back("command");
    yaml_set_path(lines, p, "builtin", 0, lines.size(), 0);
  } else if (g_ui.ext_cmd->value()[0]) {
    p.clear(); p.push_back("ask"); p.push_back("local"); p.push_back("tool"); p.push_back("command");
    yaml_set_path(lines, p, yaml_quote(g_ui.ext_cmd->value()), 0, lines.size(), 0);
  }

  string dir = g_cfg.config_path;
  size_t slash = dir.find_last_of("/\\");
  if (slash != string::npos) mkdirs(dir.substr(0, slash));
  if (!write_file_mode(g_cfg.config_path, join_lines(lines), 0600)) {
    set_msg("не удалось записать config.yaml");
    return false;
  }
  char err[512] = "";
  if (config_load(&g_cfg, g_home.empty() ? NULL : g_home.c_str(),
                  g_config_file.empty() ? NULL : g_config_file.c_str(), err, sizeof(err)) != 0) {
    set_msg(sfmt("конфиг сохранён, но не читается: %s", err));
    return false;
  }
  return true;
}

/* ── widgets setup ───────────────────────────────────────────────────── */

static void cb_save(Fl_Widget *, void *) {
  if (!save_settings()) return;
  set_msg("сохранено");
}

static void cb_save_restart(Fl_Widget *, void *) {
  if (!save_settings()) return;
  long st = 0;
  string ans, err;
  string body = "{\"id\":1,\"method\":\"restart\",\"params\":{}}";
  if (ctl_request("POST", "/rpc", body, &st, ans, err) && st == 200) {
    set_msg("сохранено, перезапуск запрошен");
  } else {
    set_msg("сохранено; демон не ответил на restart");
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
  set_msg("перечитано");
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

static void cb_builtin_toggle(Fl_Widget *, void *) {
  bool on = g_ui.builtin->value() != 0;
  if (on) { g_ui.ext_cmd->deactivate(); if (g_ui.ext_test_btn) g_ui.ext_test_btn->deactivate(); }
  else { g_ui.ext_cmd->activate(); if (g_ui.ext_test_btn) g_ui.ext_test_btn->activate(); }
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

static void cb_autostart(Fl_Widget *, void *) {
  bool want = g_ui.autostart->value() != 0;
  string err;
  if (!autostart_apply(want, err)) {
    set_msg("автозапуск: " + err);
    update_autostart_label();
    return;
  }
  update_autostart_label();
  set_msg(want ? "автозапуск включён" : "автозапуск выключен");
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
  int d = run_approve_dialog(kSampleApprovePayload, ttl);
  set_msg(d == 0 ? "пример: разрешено" : "пример: отклонено/таймаут");
}

static void status_timer(void *) {
  refresh_status_label();
  if (g_ui.win && g_ui.win->shown()) Fl::repeat_timeout(2.0, status_timer, NULL);
}

static void cb_new_token_dummy(Fl_Widget *, void *) {}

static Fl_Button *g_token_btn = NULL;

static void build_ui() {
  int W = 860, H = 590;
  Fl_Window *win = new Fl_Window(W, H, "c-dshnc — настройки");
  g_ui.win = win;

  g_status = new Fl_Output(10, 8, W - 110, 26);
  g_status->value("демон: проверяю…");
  Fl_Button *top_refresh = new Fl_Button(W - 95, 8, 85, 26, "Обновить");
  top_refresh->callback(cb_refresh);

  Fl_Tabs *tabs = new Fl_Tabs(10, 40, W - 20, 476);

  /* ── settings ── */
  Fl_Group *ts = new Fl_Group(10, 64, W - 20, 452, "Настройки");
  auto label = [](int x, int y, int w, const char *t) {
    Fl_Box *b = new Fl_Box(x, y, w, 26, t);
    b->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    return b;
  };
  int y = 74;
  label(20, y, 115, "имя");
  g_ui.name = new Fl_Input(140, y, 220, 26);
  label(375, y, 60, "workdir");
  g_ui.workdir = new Fl_Input(440, y, 245, 26);
  Fl_Button *bw = new Fl_Button(690, y, 30, 26, "…");
  bw->callback(cb_browse_workdir);
  y += 32;
  label(20, y, 115, "сервер");
  g_ui.server = new Fl_Output(140, y, 220, 26);
  Fl_Button *tb = new Fl_Button(370, y, 150, 26, "Заменить токен…");
  tb->callback(cb_token);
  y += 32;
  label(20, y, 115, "id");
  g_ui.id = new Fl_Output(140, y, 220, 26);
  Fl_Button *ib = new Fl_Button(370, y, 150, 26, "Сменить ID…");
  ib->callback(cb_change_id);
  y += 32;
  label(20, y, 115, "max / base");
  g_ui.maxc = new Fl_Choice(140, y, 100, 26);
  for (const char *m : { "ro", "rw", "full" }) g_ui.maxc->add(m);
  g_ui.basec = new Fl_Choice(250, y, 100, 26);
  for (const char *m : { "ro", "rw", "full" }) g_ui.basec->add(m);
  y += 32;
  label(20, y, 115, "approver");
  g_ui.approver = new Fl_Choice(140, y, 150, 26);
  for (const char *m : { "none", "local", "server", "dsh-node" }) g_ui.approver->add(m);
  label(305, y, 65, "node id");
  g_ui.approver_node = new Fl_Input(370, y, 70, 26);
  y += 36;
  label(20, y, 130, "roots (drag&drop)");
  g_ui.roots = new RootsBrowser(155, y, 410, 92);
  Fl_Button *ra = new Fl_Button(575, y, 115, 28, "Добавить…");
  ra->callback(cb_add_root);
  Fl_Button *rr = new Fl_Button(575, y + 34, 115, 28, "Удалить");
  rr->callback(cb_remove_root);
  y += 104;
  label(20, y, 115, "arenaBytes");
  g_ui.arena_bytes = new Fl_Input(140, y, 100, 26);
  label(250, y, 70, "arenaFile");
  g_ui.arena_file = new Fl_Input(325, y, 245, 26);
  Fl_Button *af = new Fl_Button(575, y, 30, 26, "…");
  af->callback(cb_browse_arena);
  y += 32;
  label(20, y, 140, "maxConcurrent");
  g_ui.max_conc = new Fl_Input(165, y, 55, 26);
  label(235, y, 95, "pingInterval");
  g_ui.ping = new Fl_Input(335, y, 55, 26);
  label(405, y, 115, "maxPingFactor");
  g_ui.ping_factor = new Fl_Input(525, y, 55, 26);
  y += 32;
  label(20, y, 150, "SIGINT/SIGTERM");
  g_ui.sig_int = new Fl_Input(175, y, 60, 26);
  g_ui.sig_term = new Fl_Input(240, y, 60, 26);
  label(315, y, 150, "секунды на drain");
  ts->end();

  /* ── autostart ── */
  Fl_Group *ta = new Fl_Group(10, 64, W - 20, 452, "Автозапуск");
  g_ui.autostart = new Fl_Check_Button(30, 90, 360, 28, "Запускать c-dshnc при входе в систему");
  g_ui.autostart->callback(cb_autostart);
  g_ui.autostart_info = new Fl_Output(30, 130, W - 80, 28);
  (new Fl_Box(30, 175, W - 80, 80,
             "Linux: systemd --user юнит (~/.config/systemd/user/)\n"
             "macOS: LaunchAgent (~/Library/LaunchAgents/)\n"
             "Windows: ключ HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Run\n\n"
             "Кнопка сразу включает или выключает автозапуск; текущий процесс не перезапускается."))
      ->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
  ta->end();

  /* ── approve ── */
  Fl_Group *tp = new Fl_Group(10, 64, W - 20, 452, "Approve");
  g_ui.builtin = new Fl_Check_Button(30, 92, 370, 28, "Спрашивать локально встроенным диалогом");
  g_ui.builtin->callback(cb_builtin_toggle);
  Fl_Button *demo = new Fl_Button(410, 92, 150, 28, "Проверить диалог");
  demo->callback(cb_demo_approve);
  (new Fl_Box(30, 136, 170, 26, "внешняя команда"))->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
  g_ui.ext_cmd = new Fl_Input(210, 136, 470, 26);
  g_ui.ext_test_btn = new Fl_Button(690, 136, 110, 26, "Проверить");
  g_ui.ext_test_btn->callback(cb_test_external);
  (new Fl_Box(30, 172, 170, 26, "TTL вопроса, сек"))->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
  g_ui.ttl = new Fl_Input(210, 172, 100, 26);
  (new Fl_Box(30, 222, W - 80, 100,
             "Если включён встроенный диалог, демон запускает c-dshnc gui --approve\n"
             "на каждый запрос локального апрува (ask.local.tool.command: builtin).\n"
             "Возврат: 0 — разрешено, 1 — отказ/таймаут.\n"
             "Кнопка «Проверить» рядом с внешней командой запускает её с примером запроса."))
      ->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
  tp->end();

  tabs->end();

  g_ui.msg = new Fl_Output(10, 526, 330, 26);
  Fl_Button *save = new Fl_Button(350, 526, 100, 26, "Сохранить");
  save->callback(cb_save);
  Fl_Button *sr = new Fl_Button(455, 526, 215, 26, "Сохранить и перезапустить");
  sr->callback(cb_save_restart);
  Fl_Button *rl = new Fl_Button(675, 526, 110, 26, "Перечитать");
  rl->callback(cb_reload);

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
  build_ui();
  fill_settings();
  refresh_status_label();
  Fl::add_timeout(2.0, status_timer, NULL);
  int rc = Fl::run();
  curl_global_cleanup();
  return rc;
}
