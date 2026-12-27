// Copyright 2026 Jabern
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// wv2host: the native browser engine (CEF) behind Wine's WebView2Loader.dll.
//
// Wine starts it with a Unix socket (wv2ipc.h) and one or more WebViews are then
// created in it. Each browser is an X child window of the X window Wine gives a
// WebView's child window, so Chromium draws, scrolls and takes input natively.
// The page side of WebView2 (chrome.webview, host objects, scripts run on every
// document, ExecuteScript, DOMContentLoaded) is done with the DevTools protocol.
//
//   wv2host --ipc-fd=N --cache-path=DIR [chromium switches]

#include <dlfcn.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/XInput2.h>
#undef Status
#include <dirent.h>
#include <ftw.h>
#include <poll.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <csignal>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>

#include <strings.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <regex>
#include <functional>
#include <cstdarg>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <locale>
#include <sstream>
#include <fstream>
#include <map>
#include <memory>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "include/base/cef_callback.h"
#include "include/cef_app.h"
#include "include/cef_browser.h"
#include "include/cef_client.h"
#include "include/cef_command_handler.h"
#include "include/cef_command_ids.h"
#include "include/cef_id_mappers.h"
#include "include/cef_devtools_message_observer.h"
#include "include/cef_jsdialog_handler.h"
#include "include/wrapper/cef_helpers.h"
#include "include/cef_permission_handler.h"
#include "include/cef_scheme.h"
#include "include/cef_download_handler.h"
#include "include/cef_cookie.h"
#include "include/cef_frame_handler.h"
#include "include/cef_image.h"
#include "include/cef_parser.h"
#include "include/cef_ssl_info.h"
#include "include/cef_x509_certificate.h"
#include "include/cef_request_context.h"
#include "include/cef_resource_handler.h"
#include "include/cef_stream.h"
#include "include/cef_urlrequest.h"
#include "include/cef_v8.h"
#include "include/cef_render_process_handler.h"
#include "include/cef_version.h"
#include "include/wrapper/cef_stream_resource_handler.h"
#include "include/wrapper/cef_closure_task.h"
#include "include/wrapper/cef_helpers.h"

extern "C" {
#include "wv2ipc.h"
}

// ---------------------------------------------------------------------------
// Messages

struct PageNotification {
  uint32_t frame = 0, os_id = 0;
  std::string title, body, icon, tag, origin;
  bool require_interaction = false;
};

struct Msg {
  uint32_t type = 0, view = 0, req = 0;
  std::vector<std::string> fields;

  const std::string& str(size_t i) const {
    static const std::string empty;
    return i < fields.size() ? fields[i] : empty;
  }
  long num(size_t i) const { return strtol(str(i).c_str(), nullptr, 10); }
};

static Msg make_msg(uint32_t type, uint32_t view, uint32_t req, std::vector<std::string> fields = {}) {
  Msg m;
  m.type = type;
  m.view = view;
  m.req = req;
  m.fields = std::move(fields);
  return m;
}

static int ipc_fd = -1;
static std::mutex ipc_write_lock;
static Display* watch_display = nullptr;
static bool focus_given = false;    // UI thread: the application gives a page the focus just now
static int xi_opcode = 0;    // XInput 2, when it reports mouse buttons to watch_display
static int damage_event = 0;   // the first event of XDamage, 0 without it
static std::mutex hidden_extension_views_lock;
static std::set<uint32_t> hidden_extension_view_ids;
// Browser windows the page opened that belong to no WebView (popups the application left to
// the default handling): nothing about them goes to Wine
static const uint32_t kPopupView = 0xfffffffe;
static bool is_hidden_extension_view_id(uint32_t view_id) {
  if (!view_id) return false;
  if (view_id == kPopupView) return true;
  std::lock_guard<std::mutex> lock(hidden_extension_views_lock);
  return hidden_extension_view_ids.count(view_id) != 0;
}
static void set_hidden_extension_view_id(uint32_t view_id, bool hidden) {
  if (!view_id) return;
  std::lock_guard<std::mutex> lock(hidden_extension_views_lock);
  if (hidden) hidden_extension_view_ids.insert(view_id);
  else hidden_extension_view_ids.erase(view_id);
}

static FILE* host_log_file = nullptr;
static void hlog(const char* fmt, ...) {
  const char* path = getenv("WV2HOST_LOG");
  if (!path || !*path) return;
  if (!host_log_file) host_log_file = fopen(path, "a");
  if (!host_log_file) return;
  static const bool times = getenv("WV2HOST_LOG_TIMES") != nullptr;
  if (times) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(host_log_file, "%ld.%06ld ", (long)ts.tv_sec, ts.tv_nsec / 1000);
  }
  va_list ap;
  va_start(ap, fmt);
  vfprintf(host_log_file, fmt, ap);
  va_end(ap);
  fputc('\n', host_log_file);
  fflush(host_log_file);
}

static bool write_all(const void* data, size_t size) {
  const char* p = static_cast<const char*>(data);
  while (size) {
    ssize_t n = write(ipc_fd, p, size);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    size -= n;
  }
  return true;
}

static bool read_all(void* data, size_t size) {
  char* p = static_cast<char*>(data);
  while (size) {
    ssize_t n = read(ipc_fd, p, size);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    size -= n;
  }
  return true;
}

static void send_msg(const Msg& m) {
  if (is_hidden_extension_view_id(m.view)) return;
  std::string buf;
  auto put32 = [&](uint32_t v) { buf.append(reinterpret_cast<const char*>(&v), 4); };
  put32(0);  // size, filled in below
  put32(m.type);
  put32(m.view);
  put32(m.req);
  for (const auto& f : m.fields) {
    put32(static_cast<uint32_t>(f.size()));
    buf += f;
  }
  uint32_t size = static_cast<uint32_t>(buf.size() - 4);
  memcpy(&buf[0], &size, 4);
  std::lock_guard<std::mutex> lock(ipc_write_lock);
  write_all(buf.data(), buf.size());
}

static bool read_msg(Msg* m) {
  uint32_t size, head[3];
  if (!read_all(&size, 4) || size < 12 || size > 512u * 1024 * 1024) return false;
  if (!read_all(head, 12)) return false;
  m->type = head[0];
  m->view = head[1];
  m->req = head[2];
  m->fields.clear();
  size -= 12;
  while (size >= 4) {
    uint32_t len;
    if (!read_all(&len, 4) || len > size - 4) return false;
    std::string f(len, '\0');
    if (len && !read_all(&f[0], len)) return false;
    m->fields.push_back(std::move(f));
    size -= 4 + len;
  }
  return size == 0;
}

// Requests to Wine that the calling thread waits for; replies are delivered by the
// reader thread, so a waiting browser thread doesn't need to run its message loop.
static std::mutex wait_lock;
static std::condition_variable wait_cond;
static std::map<uint32_t, Msg> wait_replies;
static std::set<uint32_t> wait_pending;
static std::atomic<uint32_t> next_req{1};
static std::atomic<bool> ipc_closed{false};
static std::set<uint32_t> wait_closed_views;  // views the loader has closed (under wait_lock)

// Navigation waits have no time limit, as on Windows: the application's handlers may show a
// dialog of their own and still cancel. The loader answers every request, also for a closed
// view, and the wait ends when the view closes or the loader goes away.
static const int navigation_wait_ms = -1;
// A wait with no time limit says so in the log while it lasts
static const int wait_log_ms = 300000;

// Waits until the loader answers, closes the request's view or goes away, or timeout_ms
// passes (-1: no limit); false without an answer
static bool request_sync(Msg m, Msg* reply, int timeout_ms) {
  if (is_hidden_extension_view_id(m.view)) {
    if (reply) *reply = Msg{};
    return false;
  }
  m.req = next_req++;
  {
    std::lock_guard<std::mutex> lock(wait_lock);
    wait_pending.insert(m.req);
  }
  send_msg(m);
  std::unique_lock<std::mutex> lock(wait_lock);
  if (wait_closed_views.count(m.view)) {
    wait_pending.erase(m.req);
    return false;
  }
  auto answered = [&] { return wait_replies.count(m.req) || ipc_closed || wait_closed_views.count(m.view); };
  bool ok = true;
  if (timeout_ms < 0) {  // no time limit
    int waited = 0;
    while (!wait_cond.wait_for(lock, std::chrono::milliseconds(wait_log_ms), answered)) {
      waited += wait_log_ms;
      hlog("request_sync_waiting type=%u view=%u req=%u for %d ms", m.type, m.view, m.req, waited);
    }
  } else ok = wait_cond.wait_for(lock, std::chrono::milliseconds(timeout_ms), answered);
  wait_pending.erase(m.req);
  if (!ok) hlog("request_sync_timeout type=%u view=%u req=%u after %d ms", m.type, m.view, m.req, timeout_ms);
  if (!ok || !wait_replies.count(m.req)) return false;
  *reply = std::move(wait_replies[m.req]);
  wait_replies.erase(m.req);
  return true;
}

// Requests answered asynchronously, like web resources and host object calls.
using ReplyCallback = std::function<void(const Msg&)>;
static std::mutex async_lock;
struct AsyncRequest {
  uint32_t type, view;
  ReplyCallback callback;
};

// The answer the loader gives for a view that is gone (host_reply_default): deny or cancel
// where an empty answer would allow
static Msg default_reply(uint32_t type, uint32_t view) {
  switch (type) {
    case WV2_NAVIGATION_STARTING:
    case WV2_FRAME_NAVIGATION_STARTING:
    case WV2_DOWNLOAD_STARTING:
    case WV2_BASIC_AUTH_REQUEST:
    case WV2_SERVER_CERT_ERROR:   // 0 would be ALWAYS_ALLOW
    case WV2_CLIENT_CERT_REQUEST:
    case WV2_SCREEN_CAPTURE_STARTING:
      return make_msg(WV2_REPLY, view, 0, {"1"});
    case WV2_CONTEXT_MENU_REQUEST:
      return make_msg(WV2_REPLY, view, 0, {"1", "-1"});
    case WV2_HOST_OBJECT_CALL:
      return make_msg(WV2_HOST_OBJECT_RESULT, view, 0, {"0", "the WebView is gone"});
    default:   // the browser goes on as it would, dialogs dismissed, permissions denied
      return make_msg(WV2_REPLY, view, 0, {"0"});
  }
}
static std::map<uint32_t, AsyncRequest> async_pending;

static void request_async(Msg m, ReplyCallback callback) {
  if (is_hidden_extension_view_id(m.view)) {
    if (callback) callback(default_reply(m.type, m.view));
    return;
  }
  m.req = next_req++;
  {
    std::lock_guard<std::mutex> lock(async_lock);
    async_pending[m.req] = AsyncRequest{m.type, m.view, std::move(callback)};
  }
  send_msg(m);
}

// The same, with the reply handled on the browser's UI thread: for events the application
// may defer, so the browser keeps running while it waits
static void request_async_ui(Msg m, ReplyCallback callback) {
  request_async(std::move(m), [callback](const Msg& reply) {
    CefPostTask(TID_UI, base::BindOnce([](ReplyCallback cb, Msg r) { cb(r); }, callback, reply));
  });
}

// Synchronous host object calls (chrome.webview.hostObjects.sync): the page's renderer
// blocks on a Unix socket in a private folder, which this process answers once the
// application has answered the call. A request is the view id and three strings (object,
// member, JSON arguments), each a 32-bit length and its bytes; the reply is a JSON text
// {"ok": bool, "v": value or error message}, also with its length first.
static std::string sync_socket_path;

static bool fd_write_all(int fd, const void* data, size_t size) {
  const char* p = (const char*)data;
  while (size) {
    ssize_t n = write(fd, p, size);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    size -= n;
  }
  return true;
}

static bool fd_read_all(int fd, void* data, size_t size) {
  char* p = (char*)data;
  while (size) {
    ssize_t n = read(fd, p, size);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    size -= n;
  }
  return true;
}

static bool fd_read_string(int fd, std::string* s, uint32_t max) {
  uint32_t len;
  if (!fd_read_all(fd, &len, 4) || len > max) return false;
  s->assign(len, '\0');
  return !len || fd_read_all(fd, &(*s)[0], len);
}

static std::string json_quote(const std::string& s);

static void sync_call_ui(int fd, int browser_id, std::string frame_ident, std::string object,
                         std::string member, std::string args);

// A synchronous call from a renderer: which browser and frame it comes from, as the renderer
// knows them, then the call. Answered once the application has.
static void sync_serve_one(int fd) {
  int32_t browser_id = 0;
  std::string frame_ident, object, member, args;
  if (!fd_read_all(fd, &browser_id, 4) || !fd_read_string(fd, &frame_ident, 1024) ||
      !fd_read_string(fd, &object, 1 << 20) || !fd_read_string(fd, &member, 1 << 20) ||
      !fd_read_string(fd, &args, 256u << 20)) {
    close(fd);
    return;
  }
  CefPostTask(TID_UI, base::BindOnce(&sync_call_ui, fd, browser_id, frame_ident, object, member, args));
}

static void sync_reply(int fd, const Msg& reply);

static void sync_call_send(int fd, uint32_t view, uint32_t frame_id, const std::string& url, const std::string& object,
                           const std::string& member, const std::string& args) {
  request_async(make_msg(WV2_HOST_OBJECT_CALL, view, 0, {object, member, args, std::to_string(frame_id), url, "1"}),
                [fd](const Msg& reply) { sync_reply(fd, reply); });
}

static void sync_reply(int fd, const Msg& reply) {
  {
    bool ok = reply.num(0) != 0;
    std::string json = std::string("{\"ok\":") + (ok ? "true" : "false") + ",\"v\":" +
        (ok ? (reply.str(1).empty() ? std::string("null") : reply.str(1))
            : json_quote(reply.str(1).empty() ? std::string("the call failed") : reply.str(1))) + "}";
    uint32_t len = json.size();
    if (fd_write_all(fd, &len, 4)) fd_write_all(fd, json.data(), json.size());
    close(fd);
  }
}

static void start_sync_server() {
  const char* base = getenv("XDG_RUNTIME_DIR");
  std::string dir = std::string(base && *base ? base : "/tmp") + "/wv2host-sync-XXXXXX";
  if (!mkdtemp(&dir[0])) return;
  std::string path = dir + "/s";
  sockaddr_un addr = {};
  addr.sun_family = AF_UNIX;
  if (path.size() >= sizeof(addr.sun_path)) { rmdir(dir.c_str()); return; }
  memcpy(addr.sun_path, path.c_str(), path.size() + 1);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) { rmdir(dir.c_str()); return; }
  if (bind(fd, (sockaddr*)&addr, sizeof(addr)) || listen(fd, 16)) {
    close(fd);
    rmdir(dir.c_str());
    return;
  }
  sync_socket_path = path;
  std::thread([fd] {
    for (;;) {
      int c = accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
      if (c < 0) {
        if (errno == EINTR || errno == ECONNABORTED) continue;
        break;
      }
      std::thread(sync_serve_one, c).detach();
    }
  }).detach();
}

static void stop_sync_server() {
  if (sync_socket_path.empty()) return;
  unlink(sync_socket_path.c_str());
  rmdir(sync_socket_path.substr(0, sync_socket_path.rfind('/')).c_str());
}

// ---------------------------------------------------------------------------
// WebViews

struct View;
static std::map<uint32_t, View*> views;  // UI thread
// The UI thread's state that code on the IO thread reads: the views (the map and its View
// objects) and the extensions' state. The UI thread holds it while it handles a message that
// may change them and while it removes a view; the IO thread holds it while it reads them.
static std::recursive_mutex state_lock;
static std::mutex filters_lock;          // View::filters is read on the IO thread
static std::mutex virtual_hosts_lock;    // View::virtual_hosts is read on the IO thread

// The text of one member of a JSON object, exactly as written (not parsed and written again:
// that would turn 123 into 123.0 and sort the keys); found false if the text has no such member
static size_t json_skip_space(const std::string& t, size_t i) {
  while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r')) i++;
  return i;
}
static size_t json_skip_string(const std::string& t, size_t i) {  // t[i] is the opening quote
  for (i++; i < t.size(); i++) {
    if (t[i] == '\\') i++;
    else if (t[i] == '"') return i + 1;
  }
  return std::string::npos;
}
static size_t json_skip_value(const std::string& t, size_t i) {
  i = json_skip_space(t, i);
  if (i >= t.size()) return std::string::npos;
  if (t[i] == '"') return json_skip_string(t, i);
  if (t[i] == '{' || t[i] == '[') {
    int depth = 0;
    while (i < t.size()) {
      char c = t[i];
      if (c == '"') { i = json_skip_string(t, i); if (i == std::string::npos) return i; continue; }
      if (c == '{' || c == '[') depth++;
      else if (c == '}' || c == ']') { if (--depth == 0) return i + 1; }
      i++;
    }
    return std::string::npos;
  }
  while (i < t.size() && t[i] != ',' && t[i] != '}' && t[i] != ']' && t[i] != ' ' && t[i] != '\n' &&
         t[i] != '\r' && t[i] != '\t') i++;
  return i;
}
static bool json_member_text(const std::string& t, const std::string& key, std::string* out) {
  size_t i = json_skip_space(t, 0);
  if (i >= t.size() || t[i] != '{') return false;
  i++;
  for (;;) {
    i = json_skip_space(t, i);
    if (i >= t.size() || t[i] != '"') return false;
    size_t end = json_skip_string(t, i);
    if (end == std::string::npos) return false;
    std::string name = t.substr(i + 1, end - i - 2);  // member names here have no escapes
    i = json_skip_space(t, end);
    if (i >= t.size() || t[i] != ':') return false;
    size_t start = json_skip_space(t, i + 1), stop = json_skip_value(t, start);
    if (stop == std::string::npos) return false;
    if (name == key) { *out = t.substr(start, stop - start); return true; }
    i = json_skip_space(t, stop);
    if (i >= t.size() || t[i] != ',') return false;
    i++;
  }
}

static std::string json_text_of(const std::string& text, const std::string& key, CefRefPtr<CefValue> parsed) {
  std::string out;
  if (json_member_text(text, key, &out)) return out;
  return parsed ? CefWriteJSON(parsed, JSON_WRITER_DEFAULT).ToString() : "null";
}

static std::string json_quote(const std::string& s) {
  CefRefPtr<CefValue> v = CefValue::Create();
  v->SetString(s);
  return CefWriteJSON(v, JSON_WRITER_DEFAULT).ToString();
}

// Windows file:///C:/... URLs resolve inside the Wine prefix's C: drive.
static std::string g_drive_c;
static std::string g_cache_root;
static std::string g_profile_root;  // EBWebView, symbolic links resolved
static std::string g_profile_folder = "EBWebView";  // its name in the user data folder
static int g_profile_lock = -1;
static std::string g_volatile_cache;  // HTTP and code caches, see volatile_cache_dir
static std::map<std::string, CefRefPtr<CefRequestContext>> profile_contexts;

static std::string safe_profile_dir(const std::string& name) {
  std::string out;
  for (unsigned char c : name) {
    if (isalnum(c) || c == '-' || c == '_' || c == '.') out += static_cast<char>(c);
    else out += '_';
  }
  if (out.empty() || out == "." || out == "..") out = "Default";
  return out;
}

static void make_dirs(const std::string& path) {
  std::string current;
  for (size_t i = 0; i <= path.size(); i++) {
    if (i == path.size() || path[i] == '/') {
      if (!current.empty() && current != ".") mkdir(current.c_str(), 0755);
    }
    if (i < path.size()) current += path[i];
  }
}

struct View;
static void apply_profile_state(View* v);
static void profile_note_origin(View* v, const std::string& url);

static void register_drive_file_factory(CefRefPtr<CefRequestContext> ctx);

static CefRefPtr<CefRequestContext> get_profile_context(const std::string& name, bool in_private,
                                                        const std::string& locale) {
  if (name == "Default" && !in_private) return nullptr;  // the process's global profile
  std::string dir = safe_profile_dir(name);
  std::string key = std::string(in_private ? "private:" : "persist:") + dir + "|" + locale;
  auto it = profile_contexts.find(key);
  if (it != profile_contexts.end()) return it->second;
  CefRequestContextSettings rs;
  if (!in_private) {
    std::string path = g_profile_root + "/" + dir;
    make_dirs(path);
    CefString(&rs.cache_path).FromString(path);
    rs.persist_session_cookies = 1;
  } else {
    rs.persist_session_cookies = 0;  // empty cache_path: in-memory incognito profile
  }
  if (!locale.empty()) CefString(&rs.accept_language_list).FromString(locale);
  CefRefPtr<CefRequestContext> ctx = CefRequestContext::CreateContext(rs, nullptr);
  if (ctx) profile_contexts[key] = ctx;
  register_drive_file_factory(ctx);
  return ctx;
}

static std::string url_encode_path(const std::string& path) {
  static const char hex[] = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : path) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '~' || c == '/') {
      out += static_cast<char>(c);
    } else {
      out += '%'; out += hex[c >> 4]; out += hex[c & 15];
    }
  }
  return out;
}

static std::string url_decode_path(const std::string& path) {
  std::string out;
  for (size_t i = 0; i < path.size(); i++) {
    if (path[i] == '%' && i + 2 < path.size() && isxdigit((unsigned char)path[i + 1]) &&
        isxdigit((unsigned char)path[i + 2])) {
      auto hexval = [](char c) { return c <= '9' ? c - '0' : (tolower(c) - 'a' + 10); };
      out += static_cast<char>((hexval(path[i + 1]) << 4) | hexval(path[i + 2]));
      i += 2;
    } else {
      out += path[i];
    }
  }
  return out;
}

// The address Chromium loads for one the application gives: extension pages are served at
// wv2-extension://; file:///C:/ addresses stay, and DriveFileSchemeFactory serves them
static std::string map_file_url(const std::string& url) {
  static const char ext_prefix[] = "chrome-extension://";
  if (url.compare(0, sizeof(ext_prefix) - 1, ext_prefix) == 0)
    return "wv2-extension://" + url.substr(sizeof(ext_prefix) - 1);
  return url;
}

// The Linux folder of a Wine drive: drive_c, or where the prefix's dosdevices link points
static std::string drive_root(char letter) {
  letter = static_cast<char>(tolower(static_cast<unsigned char>(letter)));
  if (g_drive_c.empty() || letter < 'a' || letter > 'z') return "";
  if (letter == 'c') return g_drive_c;
  std::string link = g_drive_c.substr(0, g_drive_c.rfind('/')) + "/dosdevices/" + letter + ":";
  char buf[PATH_MAX];
  if (!realpath(link.c_str(), buf)) return "";
  return buf;
}

// A path under root as Windows finds it: a part with no file of that exact name matches one
// whose name differs only in case
static std::string resolve_path_case(std::string out, const std::vector<std::string>& parts) {
  for (const auto& part : parts) {
    std::string dir = out.empty() ? "/" : out;
    std::string exact = (out.empty() || out.back() != '/' ? out + "/" : out) + part;
    struct stat st;
    if (lstat(exact.c_str(), &st) != 0) {
      if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
          if (!strcasecmp(e->d_name, part.c_str())) {
            exact = (out.empty() || out.back() != '/' ? out + "/" : out) + e->d_name;
            break;
          }
        }
        closedir(d);
      }
    }
    out = exact;
  }
  return out;
}

// The Linux file of a file:///X:/ address on a Wine drive, "" for any other address
static std::string drive_file_path(const std::string& url) {
  static const char prefix[] = "file:///";
  const size_t n = sizeof(prefix) - 1;
  if (url.size() < n + 3 || strncasecmp(url.c_str(), prefix, n) || !isalpha(static_cast<unsigned char>(url[n])) ||
      url[n + 1] != ':' || url[n + 2] != '/')
    return "";
  std::string root = drive_root(url[n]);
  if (root.empty()) return "";
  std::string path = url.substr(n + 3);
  size_t mark = path.find_first_of("?#");
  if (mark != std::string::npos) path.resize(mark);
  path = url_decode_path(path);
  std::vector<std::string> parts;
  size_t pos = 0;
  while (pos <= path.size()) {
    size_t next = path.find('/', pos);
    if (next == std::string::npos) next = path.size();
    std::string part = path.substr(pos, next - pos);
    if (part == "..") return "";
    if (!part.empty() && part != ".") parts.push_back(part);
    pos = next + 1;
  }
  return resolve_path_case(root, parts);
}

static std::string unmap_file_url(const std::string& url) {
  static const char ext_prefix[] = "wv2-extension://";
  if (url.compare(0, sizeof(ext_prefix) - 1, ext_prefix) == 0)
    return "chrome-extension://" + url.substr(sizeof(ext_prefix) - 1);
  if (g_drive_c.empty()) return url;
  std::string prefix = "file://" + url_encode_path(g_drive_c) + "/";
  if (url.compare(0, prefix.size(), prefix) == 0) return "file:///C:/" + url.substr(prefix.size());
  return url;
}

// Whether a URL matches a WebView2 filter pattern, where * matches any text.
static bool wildcard_match(const char* pattern, const char* s) {
  if (!*pattern) return !*s;
  if (*pattern == '*') {
    for (;; s++) {
      if (wildcard_match(pattern + 1, s)) return true;
      if (!*s) return false;
    }
  }
  return *pattern == *s && wildcard_match(pattern + 1, s + 1);
}

// AddWebResourceRequestedFilter: '*' any characters, '?' one character, '\\*' and '\\?' themselves,
// matched against the whole address without its fragment
static bool resource_filter_match(const char* p, const char* s) {
  for (;;) {
    if (!*p) return !*s;
    if (*p == '*') {
      while (*p == '*') p++;
      if (!*p) return true;
      for (; *s; s++)
        if (resource_filter_match(p, s)) return true;
      return resource_filter_match(p, s);
    }
    if (!*s) return false;
    if (*p == '?') { p++; s++; continue; }
    if (*p == '\\' && (p[1] == '*' || p[1] == '?')) p++;
    if (*p != *s) return false;
    p++; s++;
  }
}

struct ResourceFilter {
  std::string pattern;
  int context = 0;  // COREWEBVIEW2_WEB_RESOURCE_CONTEXT, 0 all
  uint32_t kinds = ~0u;   // COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS; 1: pages
};

// whether a filter's resource context takes a request of this context (fetch() requests are
// XMLHttpRequest ones for the engine)
static bool resource_context_match(int filter, int request) {
  return filter == 0 || filter == request || (filter == 8 && request == 7);
}

class Client;

// Pixels in a unit of Chromium's. X counts in pixels, CEF in units
static double page_scale = 1;
static int from_pixels(double v) { return static_cast<int>(std::floor(v / page_scale)); }
static int to_pixels(double v) { return static_cast<int>(std::lround(v * page_scale)); }

struct View {
  std::string user_agent;  // the application's, empty for Edge's default
  uint32_t id = 0;
  unsigned long parent_xid = 0;
  CefRefPtr<CefBrowser> browser;
  CefRefPtr<Client> client;
  CefRefPtr<CefRegistration> devtools_registration;
  bool context_menus = true, accelerator_keys = true;
  bool devtools_enabled = true, zoom_control = true, error_page = true, pinch_zoom = true;
  std::set<int> page_only_keys;   // pressed keys the browser must not use itself (Windows virtual keys)
  // Chromium keeps the zoom level by site. WebView2 has one for the WebView, set with ZoomFactor;
  // what the user chooses instead lasts until the next page. Levels are powers of 1.2.
  double zoom_level = 0, zoom_reported = 0;
  // How much larger than at page_scale the page is drawn, as a level that is added to those. Chromium has
  // one scale for all of a process
  double scale_level = 0;
  double scale() const { return pow(1.2, scale_level); }
  int menu_x = 0, menu_y = 0;     // where the context menu was opened, for Inspect
  std::string menu_link_url, menu_source_url;   // and on what, for "Save link as" and "Save image as"
  // IsScriptEnabled (applied from the next navigation on), IsWebMessageEnabled (new documents),
  // AreHostObjectsAllowed
  std::vector<std::function<void()>> script_waiting;  // navigations, until the page's process has it
  int script_sending = 0;
  bool script_enabled = true, script_applied = true, web_messages = true, host_objects_allowed = true;
  std::vector<ResourceFilter> filters;           // filters_lock
  std::vector<std::string> host_objects;                  // the top-level document's
  std::map<uint32_t, std::vector<std::string>> frame_host_objects;  // an iframe's, by frame id
  std::string bootstrap_id;                      // the chrome.webview script on new documents
  std::map<int, uint32_t> script_requests;       // DevTools message id -> Wine request
  std::map<int, uint32_t> document_script_requests;
  std::map<int, uint32_t> cdp_requests;
  struct Capture {
    uint32_t req = 0;
    bool jpeg = false;
    double scale = 1;   // to the pixels of an application that is not DPI aware
  };
  std::map<int, Capture> capture_requests;
  std::map<std::string, std::pair<std::string, int>> virtual_hosts;  // host -> (folder, access kind)
  std::string favicon_url;
  std::string title;
  uint32_t event_flags = 0;
  // DevTools reports targets for ProcessFailed (iframes in crashed processes), and whether
  // the application asked for these reports itself
  bool failures_watched = false, app_discovers = false;
  struct FramePage { std::string name, url; };
  struct IframeTarget { std::string url, parent; };
  std::map<std::string, IframeTarget> iframe_targets;  // DevTools targets of all WebViews
  std::string own_target;                              // the one of this WebView's page
  // Navigate was called and its navigation has not started; and: the last one was started by it
  bool app_navigation = false, nav_from_app = false;
  std::deque<FramePage> gone_frames;                   // the last iframes that lost their CEF frame
  std::vector<std::string> crashed_frames;             // name, url...: reported together
  int crashed_reason = 0, crashed_code = 0;
  std::map<uint32_t, CefRefPtr<CefDownloadItemCallback>> download_callbacks;
  std::set<uint32_t> broken_downloads;   // interrupted, not paused: only Resume does something
  // what the user chose "Save as" for in the context menu, and when
  std::map<std::string, std::chrono::steady_clock::time_point> save_as_urls;
  std::map<std::string, uint32_t> frame_ids;       // CefFrame identifier -> our id
  std::map<uint32_t, std::string> frame_names;
  std::map<uint32_t, CefRefPtr<CefFrame>> frame_refs;
  std::map<uint32_t, std::string> frame_identifiers;
  // the page's script contexts, from Runtime.executionContextCreated: what a binding call
  // comes from is taken from these, never from what the page says
  struct ScriptContext { std::string frame_ident, name; bool is_default = false; std::string origin; std::string frame_key; };
  std::map<int, ScriptContext> contexts;
  // DevTools frame id -> our frame id, learned by a token the host sends to the frame
  std::map<std::string, uint32_t> devtools_frames;
  std::map<std::string, std::pair<uint32_t, std::string>> hello_tokens;   // token -> our frame id, or a NewFrame's key
  bool hellos_posted = false;
  std::deque<std::pair<std::string, int>> unplaced_calls;  // payload, context, until their frame is known
  std::set<uint32_t> frame_load_failed;
  std::set<uint32_t> frame_dom_sent;
  // An iframe's navigations, by frame id: the one announced to the application whose page has
  // not begun to load, and the one whose page loads now
  struct FrameNav {
    uint64_t pending = 0, current = 0;
    uint64_t coming = 0;            // as View::nav_coming
    std::string pending_url, current_url, coming_url;
  };
  std::map<uint32_t, FrameNav> frame_navs;
  struct ExtensionState {
    std::string id, path;
    bool enabled = false;
    std::vector<std::string> script_ids;
  };
  std::map<std::string, ExtensionState> extensions;
  struct ExtensionMenuCommand {
    std::string ext_id, item_id, parent_id, type;
    std::string media_type, link_url, src_url, page_url, frame_url, selection_text;
    bool editable = false, was_checked = false, checked = false;
    uint32_t frame_id = 0;
  };
  std::map<int, ExtensionMenuCommand> extension_menu_commands;
  std::map<int, std::string> extension_menu_icons;
  std::map<int, std::string> context_menu_actions;
  std::map<int, std::string> extension_script_requests;
  struct ExtEvalRequest { bool background = false; std::string runtime_key; uint32_t view = 0, frame = 0, req = 0; };
  std::map<int, ExtEvalRequest> ext_eval_requests;
  std::map<int, std::function<void(bool, const std::string&)>> cdp_callbacks;  // DevTools message id
  struct PermissionIntent { uint32_t frame = 0; uint64_t time = 0; };
  std::map<int, std::deque<PermissionIntent>> permission_intents;
  std::map<std::string, PageNotification> notifications;   // web notifications by page id
  // dedicated workers, through DevTools sessions attached to them (Target.setAutoAttach)
  struct Worker {
    std::string session, url;
    uint32_t frame = 0, parent = 0;   // the frame, or the worker, that created it
  };
  // Iframes with a process of their own (of another site), through DevTools sessions attached
  // to them before their page runs: what the page's session is given is given to each
  struct DocumentScript { int message = 0; std::string id, source, world; };
  std::vector<DocumentScript> document_scripts;       // in the page's session, without our bootstrap
  struct FrameSession {
    std::string target, parent;                       // DevTools' frame id; the session it was attached in
    std::string attached;                             // the event's parameters
    bool app = false;                                 // the application was told of it
    std::string bootstrap;                            // its id in this session
    std::map<int, std::string> scripts;               // DocumentScript::message -> its id in this session
    std::map<int, int> contexts;                      // script context -> its number in View::contexts
  };
  std::map<std::string, FrameSession> frame_sessions;
  // numbers of the sessions' contexts: each process counts its own from 1
  std::map<int, std::pair<std::string, int>> session_contexts;
  int next_session_context = -1;
  std::map<std::string, std::function<void(bool, CefRefPtr<CefDictionaryValue>)>> session_callbacks;  // session#id
  CefRefPtr<CefDictionaryValue> user_agent_params, media_params;   // as last given to the page's session
  struct AppAttach { bool waits = false; CefRefPtr<CefListValue> filter; };
  std::map<std::string, AppAttach> app_attach;        // the application's Target.setAutoAttach, by session
  std::map<std::string, std::string> worker_parents;  // worker session -> the session it was attached in
  bool workers_attached = false;
  uint32_t next_worker_id = 1;
  int next_session_msg = 1 << 30;
  std::map<uint32_t, Worker> workers;
  std::map<std::string, uint32_t> worker_sessions;
  std::deque<std::pair<std::string, uint32_t>> worker_intents;   // script URL, frame id
  std::map<int, uint32_t> session_cdp_requests;   // DevTools message id -> request, for a session
  // commands devtools_session_send sent, whose replies are dropped: root ones by the id CEF
  // gave them, session ones by session and id (ids need only be unique within a session)
  std::set<int> own_root_ids;
  std::set<std::string> own_session_ids;
  // service and shared workers of the profile (ICoreWebView2Profile9), found through
  // DevTools target discovery and the ServiceWorker domain
  struct ProfileWorker {
    std::string type, url, session;
    uint32_t id = 0;
  };
  uint32_t profile_watch = 0;   // 1 service workers, 2 shared workers, 4 chrome.webview in service workers
  bool sw_enabled = false;
  std::vector<uint32_t> sw_list_requests;
  std::map<std::string, ProfileWorker> profile_workers;   // by target id
  std::map<std::string, std::pair<std::string, std::string>> sw_versions;   // target id -> registration, version
  // A CefFrame lasts until its iframe gets another process or page. Which iframe a new one
  // belongs to DevTools tells, whose frame ids stay: Page.frameAttached follows for a new iframe,
  // Page.frameStartedNavigating in the same task for one that navigates.
  // (ScriptContext::frame_key: the CefFrame a script context said it is in)
  struct NewFrame {
    CefRefPtr<CefFrame> frame;
    std::string key;
    bool fresh = true;
    std::vector<std::function<void()>> events;        // its loading, to be told once it is known
  };
  std::deque<NewFrame> new_frames;                    // not known yet
  std::map<std::string, CefRefPtr<CefFrame>> frame_objects;   // those in frame_ids
  std::map<uint32_t, uint32_t> frame_parents;
  std::string last_linked;                            // the last one Page.frameStartedNavigating placed
  std::set<uint32_t> frame_orphans;                   // without a CefFrame, but not gone
  std::mutex gestures_lock;
  uint64_t last_user_gesture = 0;
  std::map<uint32_t, uint64_t> frame_gestures;
  CefRefPtr<CefRequestContext> request_context;
  std::string profile_name = "Default";
  std::string script_locale;
  bool in_private = false;
  uint32_t next_frame_id = 1;
  // Extension-created tabs/windows are hidden CEF browsers rather than metadata only.
  bool hidden_extension_tab = false;
  bool action_popup_view = false;
  std::string action_popup_ext_key;
  unsigned long action_popup_xid = 0;
  bool hidden_close_requested = false;
  int history_steps = 0;            // asked for with GoBack and GoForward, see history_go
  bool history_asked = false;
  bool history_begun = false;       // the browser's own first page is out of the history
  bool hidden_navigate_pending = false;
  int hidden_pending_scripts = 0;
  int extension_window_id = 1;
  bool extension_tab_active = false;
  std::string hidden_initial_url;
  bool created_sent = false;
  bool load_failed = false;                      // OnLoadError was sent for this load
  // NavigationIds of the main frame: the navigation allowed and not yet committed, and the
  // committed one whose NavigationCompleted is still to come. A redirect keeps its id.
  uint64_t nav_next = 0, nav_pending = 0, nav_current = 0;
  std::string nav_pending_url, nav_current_url;
  uint64_t nav_coming = 0;          // replaced by nav_pending too late: its page still comes, before that one's
  std::string nav_coming_url;
  // What an application hears of a page comes in a fixed order, see completion_hold
  bool page_shown = false;          // OnLoadStart told of the new address, OnAddressChange need not
  bool page_dom = false;            // DOMContentLoaded was sent for the page
  bool page_titled = false;         // the application knows the page's title
  bool title_asked = false;         // title_ask waits for an answer
  int page_status = 0;              // HTTP status of the page
  uint64_t page_number = 0;         // counts the pages
  std::string page_frame;           // the frame of the page: another one has another, or the same process
  std::string cancelled_url;        // of a navigation the application cancelled, whose abort may still come
  uint64_t pending_abort = 0;       // the abort that may be of nav_pending, see OnLoadError
  uint64_t aborts = 0, aborts_ended = 0;   // ERR_ABORTED, and the last one that was of the page
  uint64_t stop_asked = 0;          // the navigation of the page Stop was for
  bool page_blank = false;          // navigation_blank asked for the next about:blank
  bool error_shown = false;         // an error page whose place in the history is still to be told
  bool completion_held = false, completion_ok = false;
  int completion_status = 0;
  uint64_t completion_id = 0;
  bool workers_known = false;       // DevTools told of the profile's service workers, and goes on to
  bool app_watches_workers = false; // the application turned on DevTools' ServiceWorker domain
  int pending_setup = 0;                         // DevTools calls to finish before WV2_CREATED
};

struct DnrHeaderOp {
  std::string name, operation, value;
};

struct DnrRule {
  int id = 0;
  int priority = 1;
  std::string action;
  std::string redirect_url, redirect_extension_path, redirect_regex_substitution;
  std::string url_filter, regex_filter;
  bool is_regex = false, case_sensitive = false;
  std::vector<std::string> resource_types, excluded_resource_types;
  std::vector<std::string> request_methods, excluded_request_methods;
  std::vector<std::string> request_domains, excluded_request_domains;
  std::vector<std::string> initiator_domains, excluded_initiator_domains;
  std::vector<DnrHeaderOp> request_headers;
  std::vector<DnrHeaderOp> response_headers;
  std::string extension_id;
  std::string raw_json;
};

struct ExtensionWarRule {
  std::vector<std::string> resources, matches, extension_ids;
};

static bool extension_pattern_match(const std::string& pattern, const std::string& url) {
  if (pattern == "<all_urls>") {
    return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0 ||
           url.rfind("ws://", 0) == 0 || url.rfind("wss://", 0) == 0 ||
           url.rfind("ftp://", 0) == 0 || url.rfind("file://", 0) == 0;
  }
  auto parse = [](const std::string& s, std::string* scheme, std::string* host, std::string* path) -> bool {
    size_t p = s.find("://");
    if (p == std::string::npos) return false;
    *scheme = s.substr(0, p);
    std::string rest = s.substr(p + 3);
    size_t slash = rest.find('/');
    if (slash == std::string::npos) { *host = rest; *path = "/"; }
    else { *host = rest.substr(0, slash); *path = rest.substr(slash); }
    // Match patterns are port-agnostic: strip an optional :port from the host.
    size_t bracket = host->find(']');
    size_t colon = host->find(':');
    if (colon != std::string::npos && (host->front() != '[' || bracket == std::string::npos || colon > bracket))
      host->resize(colon);
    for (char& c : *scheme) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    for (char& c : *host) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return true;
  };
  std::string ps, ph, pp, us, uh, up;
  if (!parse(pattern, &ps, &ph, &pp) || !parse(url, &us, &uh, &up)) return false;
  if (ps == "*") {
    if (us != "http" && us != "https" && us != "ws" && us != "wss") return false;
  } else if (ps != us) return false;
  if (ph != "*") {
    if (ph.rfind("*.", 0) == 0) {
      std::string base = ph.substr(2);
      bool match = uh == base || (uh.size() > base.size() &&
          uh.compare(uh.size() - base.size(), base.size(), base) == 0 &&
          uh[uh.size() - base.size() - 1] == '.');
      if (!match) return false;
    } else if (uh != ph) return false;
  }
  return wildcard_match(pp.c_str(), up.c_str());
}

static void extension_manifest_security(const std::string& manifest_json,
                                        std::set<std::string>* permissions,
                                        std::vector<std::string>* host_permissions,
                                        std::set<std::string>* optional_permissions,
                                        std::vector<std::string>* optional_host_permissions,
                                        std::vector<ExtensionWarRule>* war_rules) {
  if (manifest_json.empty()) return;
  CefRefPtr<CefValue> parsed = CefParseJSON(manifest_json, JSON_PARSER_RFC);
  if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) return;
  CefRefPtr<CefDictionaryValue> manifest = parsed->GetDictionary();
  if (!manifest) return;
  auto add_strings = [](CefRefPtr<CefListValue> list, std::vector<std::string>* out) {
    if (!list || !out) return;
    for (size_t i = 0; i < list->GetSize(); i++) {
      CefRefPtr<CefValue> item = list->GetValue(i);
      if (item && item->GetType() == VTYPE_STRING) out->push_back(item->GetString().ToString());
    }
  };
  if (manifest->HasKey("permissions")) {
    CefRefPtr<CefValue> pv = manifest->GetValue("permissions");
    if (pv && pv->GetType() == VTYPE_LIST) {
      std::vector<std::string> list;
      add_strings(pv->GetList(), &list);
      for (const auto& p : list) {
        if (p == "<all_urls>" || p.find("://") != std::string::npos) {
          if (host_permissions) host_permissions->push_back(p);
        } else if (permissions) permissions->insert(p);
      }
    }
  }
  if (manifest->HasKey("host_permissions")) {
    CefRefPtr<CefValue> hv = manifest->GetValue("host_permissions");
    if (hv && hv->GetType() == VTYPE_LIST) add_strings(hv->GetList(), host_permissions);
  }
  if (manifest->HasKey("optional_permissions")) {
    CefRefPtr<CefValue> ov = manifest->GetValue("optional_permissions");
    if (ov && ov->GetType() == VTYPE_LIST) {
      std::vector<std::string> list;
      add_strings(ov->GetList(), &list);
      for (const auto& p : list) {
        if (p == "<all_urls>" || p.find("://") != std::string::npos) {
          if (optional_host_permissions) optional_host_permissions->push_back(p);
        } else if (optional_permissions) {
          optional_permissions->insert(p);
        }
      }
    }
  }
  if (manifest->HasKey("optional_host_permissions")) {
    CefRefPtr<CefValue> hv = manifest->GetValue("optional_host_permissions");
    if (hv && hv->GetType() == VTYPE_LIST) add_strings(hv->GetList(), optional_host_permissions);
  }
  if (manifest->HasKey("web_accessible_resources")) {
    CefRefPtr<CefValue> wv = manifest->GetValue("web_accessible_resources");
    if (wv && wv->GetType() == VTYPE_LIST) {
      CefRefPtr<CefListValue> wl = wv->GetList();
      if (wl) for (size_t i = 0; i < wl->GetSize(); i++) {
        CefRefPtr<CefValue> iv = wl->GetValue(i);
        if (!iv) continue;
        ExtensionWarRule rule;
        if (iv->GetType() == VTYPE_STRING) {
          rule.resources.push_back(iv->GetString().ToString());
          rule.matches.push_back("<all_urls>");
        } else if (iv->GetType() == VTYPE_DICTIONARY) {
          CefRefPtr<CefDictionaryValue> rd = iv->GetDictionary();
          if (!rd) continue;
          auto read_list = [&](const char* key, std::vector<std::string>* out) {
            if (!rd->HasKey(key)) return;
            CefRefPtr<CefValue> v = rd->GetValue(key);
            if (v && v->GetType() == VTYPE_LIST) add_strings(v->GetList(), out);
          };
          read_list("resources", &rule.resources);
          read_list("matches", &rule.matches);
          read_list("extension_ids", &rule.extension_ids);
        }
        if (!rule.resources.empty() && war_rules) war_rules->push_back(std::move(rule));
      }
    }
  }
}

struct ExtensionActionTabState {
  bool has_title = false;
  std::string title;
  bool has_popup = false;
  std::string popup;
  bool has_badge_text = false;
  std::string badge_text;
  bool has_badge_color = false;
  std::string badge_color;
  bool has_icon = false;
  std::string icon_path;
  bool has_enabled = false;
  bool enabled = true;
};
struct ExtensionRuntime {
  std::string key;
  std::string id;
  std::string path;
  std::string profile_name = "Default";
  bool in_private = false;
  std::string manifest_json;
  CefRefPtr<CefDictionaryValue> manifest;
  CefRefPtr<CefRequestContext> request_context;
  std::set<uint32_t> views;
  std::set<uint32_t> enabled_views;
  // Background page / service worker browser.
  CefRefPtr<CefBrowser> background_browser;
  CefRefPtr<CefClient> background_client;
  uint64_t background_generation = 0;
  bool background_has_scripts = false;
  bool background_ready = false;
  bool background_prepared = false;
  std::string background_url;
  std::string background_html_path;
  struct PendingDispatch {
    std::string dispatch_id, msg_json, sender_json;
  };
  std::deque<PendingDispatch> pending_background;
  // chrome.storage areas.
  CefRefPtr<CefDictionaryValue> storage_local;
  CefRefPtr<CefDictionaryValue> storage_sync;
  CefRefPtr<CefDictionaryValue> storage_session;
  std::string storage_file;
  std::string permissions_file;
  struct DnrRuleset {
    std::string id, path;
    bool enabled = false;
    std::vector<DnrRule> rules;
  };
  std::vector<DnrRuleset> dnr_static;
  std::vector<DnrRule> dnr_dynamic;
  std::vector<DnrRule> dnr_session;
  std::string dnr_file;
  std::set<std::string> permissions;
  std::vector<std::string> host_permissions;
  std::set<std::string> optional_permissions;
  std::vector<std::string> optional_host_permissions;
  std::map<uint32_t, std::string> active_tab_grants;
  std::vector<ExtensionWarRule> war_rules;
  struct ExtensionAlarm {
    std::string name;
    double scheduled_time = 0;
    double period_in_minutes = 0;
  };
  std::map<std::string, ExtensionAlarm> alarms;
  uint64_t alarm_generation = 0;
  std::map<std::string, std::string> notifications;
  std::map<std::string, uint32_t> notification_os_ids;
  std::map<std::string, std::string> notification_icon_temp;
  bool has_action = false, action_enabled = true;
  std::string action_popup, action_title, action_popup_override, action_title_override;
  bool action_has_popup_override = false, action_has_title_override = false;
  std::string action_badge_text;
  std::string action_badge_color = "[0,0,0,255]";
  std::string action_icon_path;
  bool action_has_icon_override = false, action_has_icon = false;
  std::map<uint32_t, ExtensionActionTabState> action_tab_states;
  std::map<std::string, std::string> context_menus;
  int next_context_menu_id = 1;
};

static bool extension_has_permission(ExtensionRuntime* rt, const std::string& permission) {
  return rt && rt->permissions.count(permission) > 0;
}
static bool extension_host_permission_matches(ExtensionRuntime* rt, const std::string& url) {
  if (!rt) return false;
  for (const auto& p : rt->host_permissions)
    if (extension_pattern_match(p, url)) return true;
  return false;
}

static std::map<std::string, std::unique_ptr<ExtensionRuntime>> extension_runtimes;  // UI thread
static std::mutex extension_grant_cache_lock;
static std::map<std::string, std::string> extension_grant_cache;

static std::string extension_permissions_state_json(ExtensionRuntime* rt) {
  if (!rt) return "{}";
  std::string out = "{\"permissions\":[";
  bool first = true;
  for (const auto& p : rt->permissions) {
    if (!first) out += ",";
    first = false;
    out += json_quote(p);
  }
  out += "],\"origins\":[";
  first = true;
  for (const auto& o : rt->host_permissions) {
    if (!first) out += ",";
    first = false;
    out += json_quote(o);
  }
  out += "]}";
  return out;
}

static void extension_update_grant_cache(ExtensionRuntime* rt) {
  if (!rt) return;
  std::string state = extension_permissions_state_json(rt);
  std::lock_guard<std::mutex> lock(extension_grant_cache_lock);
  extension_grant_cache[rt->id] = state;
}
struct ExtensionRootInfo {
  std::string folder;
  std::string manifest_json;
  std::vector<ExtensionWarRule> war_rules;
};
static std::mutex extension_roots_lock;
static std::map<std::string, ExtensionRootInfo> extension_roots;
static void extension_register_root(const std::string& id, const std::string& folder,
                                    const std::string& manifest_json) {
  ExtensionRootInfo info;
  info.folder = folder;
  info.manifest_json = manifest_json;
  std::set<std::string> ignored_permissions, ignored_optional;
  std::vector<std::string> ignored_hosts, ignored_optional_hosts;
  extension_manifest_security(manifest_json, &ignored_permissions, &ignored_hosts,
                              &ignored_optional, &ignored_optional_hosts, &info.war_rules);
  std::lock_guard<std::mutex> lock(extension_roots_lock);
  extension_roots[id] = std::move(info);
}

static bool extension_war_allows(const ExtensionRootInfo& root, const std::string& extension_id,
                                 const std::string& path, const std::string& origin_url) {
  std::string rel = path;
  while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
  for (const auto& rule : root.war_rules) {
    bool resource_ok = false;
    for (const auto& res : rule.resources) {
      std::string pattern = res;
      while (!pattern.empty() && pattern[0] == '/') pattern.erase(0, 1);
      if (wildcard_match(pattern.c_str(), rel.c_str())) { resource_ok = true; break; }
    }
    if (!resource_ok) continue;
    for (const auto& match : rule.matches)
      if (extension_pattern_match(match, origin_url)) return true;
    for (const auto& eid : rule.extension_ids) {
      if (origin_url.rfind("chrome-extension://" + eid + "/", 0) == 0 ||
          origin_url.rfind("wv2-extension://" + eid + "/", 0) == 0 ||
          origin_url == "chrome-extension://" + eid ||
          origin_url == "wv2-extension://" + eid) return true;
    }
    (void)extension_id;
  }
  return false;
}

static bool extension_resource_access_allowed(const std::string& url, const std::string& initiator,
                                              const std::string& document_url, bool is_main_frame,
                                              bool privileged) {
  if (privileged) return true;
  std::string ext_id, path;
  static const char ext_prefix[] = "chrome-extension://";
  static const char int_prefix[] = "wv2-extension://";
  size_t start = 0;
  if (url.rfind(ext_prefix, 0) == 0) start = sizeof(ext_prefix) - 1;
  else if (url.rfind(int_prefix, 0) == 0) start = sizeof(int_prefix) - 1;
  else return true;
  size_t slash = url.find('/', start);
  ext_id = url.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
  path = slash == std::string::npos ? "/" : url.substr(slash);
  size_t mark = path.find_first_of("?#");
  if (mark != std::string::npos) path.resize(mark);
  path = url_decode_path(path);
  ExtensionRootInfo root;
  {
    std::lock_guard<std::mutex> lock(extension_roots_lock);
    auto it = extension_roots.find(ext_id);
    if (it == extension_roots.end()) return false;
    root = it->second;
  }
  auto is_own = [&](const std::string& u) {
    return u == "chrome-extension://" + ext_id || u == "wv2-extension://" + ext_id ||
           u.rfind("chrome-extension://" + ext_id + "/", 0) == 0 ||
           u.rfind("wv2-extension://" + ext_id + "/", 0) == 0;
  };
  if (is_own(initiator) || is_own(document_url)) return true;
  if (is_main_frame && (initiator.empty() || initiator == "null")) return true;
  std::string origin = (!initiator.empty() && initiator != "null") ? initiator : document_url;
  if (origin.empty()) return is_main_frame;
  if (is_own(origin)) return true;
  return extension_war_allows(root, ext_id, path, origin);
}
static std::string extension_options_page_for_manifest(const std::string& manifest_json);
struct ExtensionVirtualTab {
  uint32_t id = 0;
  std::string profile_key, url, title;
  int window_id = 1;
  bool active = false, incognito = false;
};
struct ExtensionVirtualWindow {
  int id = 0;
  std::string profile_key;
  bool incognito = false;
  std::vector<uint32_t> tab_ids;
};
static std::map<uint32_t, ExtensionVirtualTab> extension_virtual_tabs;
static std::map<int, ExtensionVirtualWindow> extension_virtual_windows;
static uint32_t next_extension_virtual_tab = 2000;
static int next_extension_virtual_window = 2;
static std::string extension_runtime_profile_key(const std::string& key) {
  size_t bar = key.find('|');
  return bar == std::string::npos ? key : key.substr(0, bar);
}

static std::string extension_fetch_rewrite_js() {
  return R"JS(
  try {
    const __wv2FixUrl = function(u) {
      return (typeof u === 'string' && u.indexOf('chrome-extension://') === 0)
        ? 'wv2-extension://' + u.slice(19) : u;
    };
    if (window.fetch) {
      const __wv2OrigFetch = window.fetch;
      window.fetch = function(input, init) {
        try {
          if (typeof input === 'string') input = __wv2FixUrl(input);
          else if (input && typeof input === 'object' && typeof input.url === 'string' &&
                   input.url.indexOf('chrome-extension://') === 0) {
            input = new Request(__wv2FixUrl(input.url), input);
          }
        } catch (e) {}
        return __wv2OrigFetch.call(this, input, init);
      };
    }
    if (window.XMLHttpRequest) {
      const __wv2OrigOpen = XMLHttpRequest.prototype.open;
      XMLHttpRequest.prototype.open = function(method, url) {
        const args = Array.prototype.slice.call(arguments);
        if (typeof url === 'string' && url.indexOf('chrome-extension://') === 0)
          args[1] = 'wv2-extension://' + url.slice(19);
        return __wv2OrigOpen.apply(this, args);
      };
    }
  } catch (e) {}
  )JS";
}

static std::string extension_runtime_js() {
  return R"JS((function(){
  if (window.__wv2_ext_install) return;
  const lib = { sendRaw: null, nextReq: 1, pending: new Map(), storagePending: new Map(), states: {}, ports: new Map(), connectingPorts: new Map() };
  let isolatedMode = false;
  function currentFrameId() {
    try {
      if (typeof window.__wv2_frame_id === 'number' && window.__wv2_frame_id) return window.__wv2_frame_id;
      if (typeof window.__wv2_frame_id === 'string' && Number(window.__wv2_frame_id)) return Number(window.__wv2_frame_id);
    } catch (e) {}
    try {
      var a = null;
      if (document && document.documentElement && document.documentElement.getAttribute)
        a = document.documentElement.getAttribute('data-wv2-frame-id');
      if (a) return Number(a) || 0;
    } catch (e) {}
    return 0;
  }
  // the host calls each world itself; nothing is passed between worlds through the page
  function relayHostCall(fn, args) {}
  window.__wv2_ext_set_isolated = function() { isolatedMode = true; };
  function webRequestUrlMatches(pattern, url) {
    pattern = String(pattern || '');
    url = String(url || '');
    if (pattern === '<all_urls>') return /^(https?|wss?|ftp|file):/.test(url);
    const m = /^(\*|https?|wss?|ftp|file):\/\/([^\/]*)(\/.*)$/.exec(pattern);
    if (!m) return false;
    const um = /^([a-z][a-z0-9+.-]*):\/\/([^\/]*)(\/.*)$/i.exec(url);
    if (!um) return false;
    if (m[1] !== '*' && m[1] !== um[1].toLowerCase()) return false;
    let host = um[2].toLowerCase();
    let ph = m[2].toLowerCase();
    const stripPort = function(h) {
      const b = h.indexOf(']');
      const c = h.indexOf(':');
      return (c >= 0 && (h.charAt(0) !== '[' || b < 0 || c > b)) ? h.slice(0, c) : h;
    };
    host = stripPort(host);
    ph = stripPort(ph);
    if (ph !== '*') {
      if (ph.indexOf('*.') === 0) {
        const base = ph.slice(2);
        if (!(host === base || host.endsWith('.' + base))) return false;
      } else if (host !== ph) return false;
    }
    const esc = function(x) { return x.replace(/[.*+?^${}()|[\]\\]/g, '\\$&'); };
    try {
      const re = new RegExp('^' + m[3].split('*').map(esc).join('.*') + '$');
      return re.test(um[3]);
    } catch (e) { return false; }
  }
  function webRequestFilterMatches(filter, details) {
    filter = filter || {};
    if (Array.isArray(filter.urls) && filter.urls.length) {
      let any = false;
      for (const pat of filter.urls) if (webRequestUrlMatches(pat, details.url || '')) { any = true; break; }
      if (!any) return false;
    }
    if (Array.isArray(filter.types) && filter.types.length &&
        filter.types.indexOf(details.type) < 0) return false;
    if (typeof filter.tabId === 'number' && filter.tabId >= 0 && details.tabId !== filter.tabId) return false;
    return true;
  }
  function createEvent() {
    const set = new Set();
    const api = {
      addListener: function(fn) { if (typeof fn === 'function') set.add(fn); },
      removeListener: function(fn) { set.delete(fn); },
      hasListener: function(fn) { return set.has(fn); }
    };
    return {api: api, set: set};
  }
  function send(payload) {
    try { lib.sendRaw(payload); } catch (e) {}
  }
  function makeStorageArea(st, area) {
    const ev = createEvent();
    st.areaEvents[area] = ev.set;
    function request(op, extra, callback) {
      const req = lib.nextReq++;
      return new Promise(function(resolve, reject) {
        const entry = {op: op, resolve: resolve, reject: reject, callback: callback};
        lib.storagePending.set(req, entry);
        const payload = {t: 'ext_storage', req: req, ext: st.extId, area: area, op: op,
                         fid: currentFrameId()};
        for (const k in extra) payload[k] = extra[k];
        send(payload);
      });
    }
    return {
      get: function(keys, callback) {
        if (typeof keys === 'function') { callback = keys; keys = null; }
        return request('get', {keys: (keys === undefined ? null : keys)}, callback);
      },
      set: function(items, callback) { return request('set', {items: items}, callback); },
      remove: function(keys, callback) { return request('remove', {keys: keys}, callback); },
      clear: function(callback) { return request('clear', {}, callback); },
      onChanged: ev.api
    };
  }
  function makePortObject(st, name, senderObj) {
    const msgEv = createEvent();
    const discEv = createEvent();
    const state = {port: null, hostId: null, req: 0, queued: [], open: true};
    const port = {
      name: name || '',
      sender: senderObj,
      onMessage: msgEv.api,
      onDisconnect: discEv.api,
      postMessage: function(m) {
        if (!state.open) return;
        let checked;
        try { checked = JSON.parse(JSON.stringify(m === undefined ? null : m)); }
        catch (e) { return; }
        if (state.hostId) {
          send({t: 'ext_port_post', ext: st.extId, portId: state.hostId, msg: checked,
                fid: currentFrameId()});
        } else {
          state.queued.push(checked);
        }
      },
      disconnect: function() {
        if (!state.open) return;
        state.open = false;
        if (state.hostId) {
          lib.ports.delete(String(state.hostId));
          send({t: 'ext_port_disconnect', ext: st.extId, portId: state.hostId,
                fid: currentFrameId()});
        }
      }
    };
    state.port = port;
    return {port: port, state: state, msgSet: msgEv.set, discSet: discEv.set, st: st};
  }
  window.__wv2_ext_install = function(sendFn) { lib.sendRaw = sendFn; };
  window.__wv2_ext_init = function(extId, baseUrl, manifestJson, grantedJson) {
    extId = String(extId);
    if (lib.states[extId]) return lib.states[extId].chrome;
    let manifest = {};
    try { manifest = (typeof manifestJson === 'string') ? JSON.parse(manifestJson) : (manifestJson || {}); }
    catch (e) { manifest = {}; }
    baseUrl = String(baseUrl || '');
    const msgEvent = createEvent();
    const connectEvent = createEvent();
    const storageEvent = createEvent();
    const onInstalled = createEvent();
    const onStartup = createEvent();
    const rt = {
      id: extId,
      lastError: undefined,
      getURL: function(p) {
        p = String(p || '');
        while (p.charAt(0) === '/') p = p.slice(1);
        return baseUrl + p;
      },
      getManifest: function() { return manifest; },
      onMessage: msgEvent.api,
      onConnect: connectEvent.api,
      onInstalled: onInstalled.api,
      onStartup: onStartup.api,
      sendMessage: function(message, callback) {
        if (typeof callback !== 'function') callback = undefined;
        const req = lib.nextReq++;
        return new Promise(function(resolve, reject) {
          let payload;
          try {
            payload = {t: 'ext_send', req: req, ext: extId, msg: message, fid: currentFrameId()};
            payload = JSON.parse(JSON.stringify(payload));
          } catch (e) {
            rt.lastError = {message: String(e)};
            if (callback) { try { callback(undefined); } catch (_) {} }
            reject(e);
            return;
          }
          lib.pending.set(req, {resolve: resolve, reject: reject, callback: callback});
          send(payload);
        });
      },
      connect: function(info) { return connectPort('runtime', info || {}, 0); },
      openOptionsPage: function(callback) { return runtimeRequest('openOptionsPage', {}, callback); }
    };
    const storage = {
      local: null,
      sync: null,
      session: null,
      onChanged: storageEvent.api
    };
    const st = {extId: extId, baseUrl: baseUrl, manifest: manifest, runtime: rt, storage: storage,
                msgListeners: msgEvent.set, connectListeners: connectEvent.set,
                storageListeners: storageEvent.set,
                areaEvents: {}, webRequestEvents: {},
                onInstalled: onInstalled.set, onStartup: onStartup.set, chrome: null};
    storage.local = makeStorageArea(st, 'local');
    storage.sync = makeStorageArea(st, 'sync');
    storage.session = makeStorageArea(st, 'session');
    function connectPort(kind, info, tabId) {
      const name = info && info.name ? String(info.name) : '';
      const frameId = info && info.frameId !== undefined ? (Number(info.frameId) || 0) : 0;
      const req = lib.nextReq++;
      const box = makePortObject(st, name, undefined);
      box.state.req = req;
      lib.connectingPorts.set(req, {st: st, box: box, kind: kind, tabId: tabId, frameId: frameId});
      let checked;
      try {
        checked = JSON.parse(JSON.stringify({t: 'ext_connect', req: req, ext: extId, kind: kind,
          name: name, tabId: tabId || 0, frameId: frameId, fid: currentFrameId()}));
      } catch (e) {
        checked = {t: 'ext_connect', req: req, ext: extId, kind: kind, name: name,
                   tabId: tabId || 0, frameId: frameId};
      }
      send(checked);
      return box.port;
    }
    function scriptExpression(details) {
      if (!details) return null;
      if (typeof details.code === 'string') return details.code;
      if (details.func !== undefined && details.func !== null) {
        let src = '';
        if (typeof details.func === 'function') src = Function.prototype.toString.call(details.func);
        else src = String(details.func);
        const args = Array.isArray(details.args) ? details.args : [];
        try { return '(' + src + ').apply(null, ' + JSON.stringify(args) + ')'; }
        catch (e) { return '(' + src + ').apply(null, [])'; }
      }
      return null;
    }
    function scriptRequest(tabId, frameId, code, wrap, api) {
      const req = lib.nextReq++;
      return new Promise(function(resolve, reject) {
        let payload;
        try {
          payload = JSON.parse(JSON.stringify({t: 'ext_exec_script', req: req, ext: extId,
            tabId: tabId || 0, frameId: frameId || 0, code: code, api: api || '',
            fid: currentFrameId()}));
        } catch (e) { reject(e); return; }
        lib.pending.set(req, {
          resolve: function(value) { resolve(wrap ? wrap(value) : value); },
          reject: reject
        });
        send(payload);
      });
    }
    const scripting = {
      executeScript: function(injection, callback) {
        if (typeof callback !== 'function') callback = undefined;
        return new Promise(function(resolve, reject) {
          const target = (injection && injection.target) || {};
          const frameIds = target.frameIds;
          const frameId = (Array.isArray(frameIds) && frameIds.length) ? (Number(frameIds[0]) || 0) : 0;
          const code = scriptExpression(injection);
          if (!code) {
            if (callback) { try { callback(undefined); } catch (_) {} }
            reject(new Error('Invalid injection'));
            return;
          }
          scriptRequest(target.tabId, frameId, code, null, 'scripting').then(function(value) {
            const arr = [{frameId: frameId, result: value === undefined ? null : value}];
            if (callback) { try { callback(arr); } catch (_) {} }
            resolve(arr);
          }, function(err) {
            if (callback) { try { callback(undefined); } catch (_) {} }
            reject(err);
          });
        });
      }
    };
    function tabsRequest(op, extra, callback) {
      const req = lib.nextReq++;
      return new Promise(function(resolve, reject) {
        let payload;
        try {
          payload = {t: 'ext_tabs_op', req: req, ext: extId, op: op,
                     fid: currentFrameId()};
          for (const k in extra) payload[k] = extra[k];
          payload = JSON.parse(JSON.stringify(payload));
        } catch (e) {
          if (callback) { try { callback(undefined); } catch (_) {} }
          reject(e);
          return;
        }
        lib.pending.set(req, {resolve: resolve, reject: reject, callback: callback});
        send(payload);
      });
    }
    function runtimeRequest(op, extra, callback) {
      const req = lib.nextReq++;
      return new Promise(function(resolve, reject) {
        let payload;
        try {
          payload = {t: 'ext_runtime_op', req: req, ext: extId, op: op,
                     fid: currentFrameId()};
          for (const k in extra) payload[k] = extra[k];
          payload = JSON.parse(JSON.stringify(payload));
        } catch (e) {
          if (callback) { try { callback(undefined); } catch (_) {} }
          reject(e);
          return;
        }
        lib.pending.set(req, {resolve: resolve, reject: reject, callback: callback});
        send(payload);
      });
    }
    const tabs = {
      query: function(queryInfo, callback) {
        if (typeof queryInfo === 'function') { callback = queryInfo; queryInfo = null; }
        const req = lib.nextReq++;
        return new Promise(function(resolve, reject) {
          let payload;
          try {
            payload = JSON.parse(JSON.stringify({t: 'ext_tabs_query', req: req, ext: extId,
              query: queryInfo || {}, fid: currentFrameId()}));
          } catch (e) {
            if (callback) { try { callback([]); } catch (_) {} }
            reject(e);
            return;
          }
          lib.pending.set(req, {resolve: resolve, reject: reject, callback: callback});
          send(payload);
        });
      },
      get: function(tabId, callback) {
        return tabsRequest('get', {tabId: tabId || 0}, callback);
      },
      getCurrent: function(callback) {
        return tabsRequest('getCurrent', {}, callback);
      },
      executeScript: function(tabId, details, callback) {
        if (typeof details === 'function') { callback = details; details = {}; }
        if (typeof tabId === 'object' && tabId !== null) { callback = details; details = tabId; tabId = 0; }
        if (typeof callback !== 'function') callback = undefined;
        return new Promise(function(resolve, reject) {
          const code = scriptExpression(details);
          if (!code) {
            if (callback) { try { callback(undefined); } catch (_) {} }
            reject(new Error('Invalid script'));
            return;
          }
          const frameId = details && details.frameId ? (Number(details.frameId) || 0) : 0;
          scriptRequest(tabId, frameId, code, null, 'tabs').then(function(value) {
            const arr = [value === undefined ? null : value];
            if (callback) { try { callback(arr); } catch (_) {} }
            resolve(arr);
          }, function(err) {
            if (callback) { try { callback(undefined); } catch (_) {} }
            reject(err);
          });
        });
      },
      update: function(tabId, updateProperties, callback) {
        if (tabId && typeof tabId === 'object') {
          callback = updateProperties;
          updateProperties = tabId;
          tabId = 0;
        }
        return tabsRequest('update', {tabId: tabId || 0, props: updateProperties || {}}, callback);
      },
      reload: function(tabId, reloadProperties, callback) {
        if (typeof tabId === 'function') { callback = tabId; tabId = 0; }
        else if (tabId && typeof tabId === 'object') { callback = reloadProperties; reloadProperties = tabId; tabId = 0; }
        else if (typeof reloadProperties === 'function') { callback = reloadProperties; reloadProperties = null; }
        return tabsRequest('reload', {tabId: tabId || 0, props: reloadProperties || {}}, callback);
      },
      goBack: function(tabId, callback) {
        if (typeof tabId === 'function') { callback = tabId; tabId = 0; }
        return tabsRequest('goBack', {tabId: tabId || 0}, callback);
      },
      goForward: function(tabId, callback) {
        if (typeof tabId === 'function') { callback = tabId; tabId = 0; }
        return tabsRequest('goForward', {tabId: tabId || 0}, callback);
      },
      sendMessage: function(tabId, message, options, callback) {
        if (typeof options === 'function') { callback = options; options = null; }
        const req = lib.nextReq++;
        return new Promise(function(resolve, reject) {
          let payload;
          try {
            payload = JSON.parse(JSON.stringify({t: 'ext_tabs_send', req: req, ext: extId,
              tabId: tabId, frameId: (options && options.frameId) || 0, msg: message,
              fid: currentFrameId()}));
          } catch (e) {
            if (callback) { try { callback(undefined); } catch (_) {} }
            reject(e);
            return;
          }
          lib.pending.set(req, {resolve: resolve, reject: reject, callback: callback});
          send(payload);
        });
      },
      create: function(createProperties, callback) {
        return tabsRequest('create', {props: createProperties || {}}, callback);
      },
      remove: function(tabIds, callback) {
        return tabsRequest('remove', {tabIds: tabIds}, callback);
      },
      duplicate: function(tabId, callback) {
        return tabsRequest('duplicate', {tabId: tabId || 0}, callback);
      },
      connect: function(tabId, info) { return connectPort('tabs', info || {}, tabId); }
    };
    const windows = {
      WINDOW_ID_CURRENT: -2,
      WINDOW_ID_NONE: -1,
      getAll: function(queryInfo, callback) {
        if (typeof queryInfo === 'function') { callback = queryInfo; queryInfo = null; }
        return runtimeRequest('windows', {winOp: 'getAll', query: queryInfo || {}}, callback);
      },
      get: function(windowId, callback) {
        return runtimeRequest('windows', {winOp: 'get', windowId: windowId}, callback);
      },
      getCurrent: function(callback) {
        return runtimeRequest('windows', {winOp: 'getCurrent'}, callback);
      },
      getLastFocused: function(queryInfo, callback) {
        if (typeof queryInfo === 'function') { callback = queryInfo; queryInfo = null; }
        return runtimeRequest('windows', {winOp: 'getLastFocused', query: queryInfo || {}}, callback);
      },
      update: function(windowId, updateInfo, callback) {
        return runtimeRequest('windows', {winOp: 'update', windowId: windowId, props: updateInfo || {}}, callback);
      },
      create: function(createData, callback) {
        if (typeof createData === 'function') { callback = createData; createData = null; }
        return runtimeRequest('windows', {winOp: 'create', props: createData || {}}, callback);
      },
      remove: function(windowId, callback) {
        return runtimeRequest('windows', {winOp: 'remove', windowId: windowId}, callback);
      }
    };
    function dnrRequest(op, extra, callback) {
      const req = lib.nextReq++;
      return new Promise(function(resolve, reject) {
        let payload;
        try {
          payload = {t: 'ext_dnr', req: req, ext: extId, op: op, fid: currentFrameId()};
          for (const k in extra) payload[k] = extra[k];
          payload = JSON.parse(JSON.stringify(payload));
        } catch (e) {
          if (callback) { try { callback(undefined); } catch (_) {} }
          reject(e);
          return;
        }
        lib.pending.set(req, {resolve: resolve, reject: reject, callback: callback});
        send(payload);
      });
    }
    const dnr = {
      RuleActionType: {BLOCK: 'block', REDIRECT: 'redirect', ALLOW: 'allow',
                       ALLOW_ALL_REQUESTS: 'allowAllRequests',
                       UPGRADE_SCHEME: 'upgradeScheme', MODIFY_HEADERS: 'modifyHeaders'},
      ResourceType: {MAIN_FRAME: 'main_frame', SUB_FRAME: 'sub_frame', STYLESHEET: 'stylesheet',
                     SCRIPT: 'script', IMAGE: 'image', FONT: 'font', OBJECT: 'object',
                     XMLHTTPREQUEST: 'xmlhttprequest', PING: 'ping', CSP_REPORT: 'csp_report',
                     MEDIA: 'media', WEBSOCKET: 'websocket', WEBTRANSPORT: 'webtransport',
                     WEBBUNDLE: 'webbundle', OTHER: 'other'},
      RequestMethod: {CONNECT: 'connect', DELETE: 'delete', GET: 'get', HEAD: 'head',
                      OPTIONS: 'options', PATCH: 'patch', POST: 'post', PUT: 'put'},
      DomainType: {FIRST_PARTY: 'firstParty', THIRD_PARTY: 'thirdParty'},
      HeaderOperation: {APPEND: 'append', SET: 'set', REMOVE: 'remove'},
      updateDynamicRules: function(options, callback) {
        return dnrRequest('updateDynamicRules', {options: options || {}}, callback);
      },
      getDynamicRules: function(callback) {
        return dnrRequest('getDynamicRules', {}, callback);
      },
      updateSessionRules: function(options, callback) {
        return dnrRequest('updateSessionRules', {options: options || {}}, callback);
      },
      getSessionRules: function(callback) {
        return dnrRequest('getSessionRules', {}, callback);
      },
      getEnabledRulesets: function(callback) {
        return dnrRequest('getEnabledRulesets', {}, callback);
      },
      updateEnabledRulesets: function(options, callback) {
        return dnrRequest('updateEnabledRulesets', {options: options || {}}, callback);
      },
      isRegexSupported: function(info, callback) {
        if (typeof callback !== 'function') callback = undefined;
        return new Promise(function(resolve, reject) {
          const req = lib.nextReq++;
          let payload;
          try { payload = JSON.parse(JSON.stringify({t: 'ext_dnr', req: req, ext: extId,
            op: 'isRegexSupported', info: info || {}, fid: currentFrameId()})); }
          catch (e) { if (callback) callback(undefined); reject(e); return; }
          lib.pending.set(req, {resolve: resolve, reject: reject, callback: callback});
          send(payload);
        });
      }
    };
    const manifestPerms = Array.isArray(manifest.permissions) ? manifest.permissions.filter(function(x) { return typeof x === 'string'; }) : [];
    const permissionSet = new Set(manifestPerms.filter(function(p) { return p !== '<all_urls>' && p.indexOf('://') < 0; }));
    const hostPermissions = [];
    for (const p of manifestPerms) if (p === '<all_urls>' || p.indexOf('://') >= 0) hostPermissions.push(p);
    if (Array.isArray(manifest.host_permissions)) {
      for (const p of manifest.host_permissions) if (typeof p === 'string') hostPermissions.push(p);
    }
    if (grantedJson) {
      try {
        const granted = (typeof grantedJson === 'string') ? JSON.parse(grantedJson) : grantedJson;
        if (granted && Array.isArray(granted.permissions))
          granted.permissions.forEach(function(p) { if (typeof p === 'string') permissionSet.add(p); });
        if (granted && Array.isArray(granted.origins))
          granted.origins.forEach(function(o) {
            if (typeof o === 'string' && hostPermissions.indexOf(o) < 0) hostPermissions.push(o);
          });
      } catch (e) {}
    }
    function hasPermission(p) { return permissionSet.has(p); }
    function hostAllowsUrl(url) {
      let u = String(url || '');
      const m = /^([a-z][a-z0-9+.-]*):\/\/([^\/?#]*)([^?#]*)/i.exec(u);
      if (m && !m[3]) u = m[1] + '://' + m[2] + '/';
      for (const p of hostPermissions) if (webRequestUrlMatches(p, u)) return true;
      return false;
    }
    function hostAllowsPattern(pattern) {
      if (pattern === '<all_urls>') return hostPermissions.indexOf('<all_urls>') >= 0;
      let sample = String(pattern || '');
      sample = sample.replace(/^\*:\/\//, 'https://');
      sample = sample.replace(/\*/g, 'x');
      if (sample.indexOf('://') < 0) return false;
      const m = /^([a-z][a-z0-9+.-]*):\/\/([^\/?#]*)(.*)$/i.exec(sample);
      if (m && m[3].charAt(0) !== '/') sample = m[1] + '://' + m[2] + '/' + m[3];
      return hostAllowsUrl(sample);
    }
    st.hasPermission = hasPermission;
    st.hostAllowsUrl = hostAllowsUrl;
    st.permissionSet = permissionSet;
    st.hostPermissions = hostPermissions;
    function makeWebRequestEvent(eventName) {
      const listeners = [];
      return {
        eventName: eventName,
        listeners: listeners,
        api: {
          addListener: function(fn, filter, extraInfoSpec) {
            if (!hasPermission('webRequest') && !hasPermission('webRequestBlocking'))
              throw new Error('You do not have permission to use webRequest');
            if (filter && Array.isArray(filter.urls)) {
              for (const pat of filter.urls) {
                if (!hostAllowsPattern(pat))
                  throw new Error('Invalid value for argument 2: extension does not have host permission for ' + pat);
              }
            }
            const blocking = Array.isArray(extraInfoSpec) && extraInfoSpec.indexOf('blocking') >= 0;
            if (blocking && !hasPermission('webRequestBlocking'))
              throw new Error('webRequestBlocking permission required for blocking webRequest listeners');
            if (typeof fn === 'function')
              listeners.push({fn: fn, filter: filter || {}, extra: extraInfoSpec || [], blocking: blocking});
          },
          removeListener: function(fn) {
            for (let i = listeners.length - 1; i >= 0; i--) if (listeners[i].fn === fn) listeners.splice(i, 1);
          },
          hasListener: function(fn) { return listeners.some(function(l) { return l.fn === fn; }); }
        }
      };
    }
    const webRequest = {};
    const wrEventNames = ['onBeforeRequest', 'onBeforeSendHeaders', 'onSendHeaders',
                          'onHeadersReceived', 'onResponseStarted', 'onBeforeRedirect',
                          'onAuthRequired', 'onCompleted', 'onErrorOccurred'];
    for (const wrName of wrEventNames) {
      const ev = makeWebRequestEvent(wrName);
      st.webRequestEvents[wrName] = ev;
      webRequest[wrName] = ev.api;
    }
    function apiRequest(type, op, extra, callback) {
      if (typeof callback !== 'function') callback = undefined;
      const req = lib.nextReq++;
      return new Promise(function(resolve, reject) {
        let payload;
        try {
          payload = {t: type, req: req, ext: extId, op: op, fid: currentFrameId()};
          if (extra) for (const k in extra) payload[k] = extra[k];
          payload = JSON.parse(JSON.stringify(payload));
        } catch (e) {
          if (callback) { try { callback(undefined); } catch (_) {} }
          reject(e);
          return;
        }
        lib.pending.set(req, {resolve: resolve, reject: reject, callback: callback});
        send(payload);
      });
    }
    function permissionsRequest(op, perms, callback) {
      if (typeof callback !== 'function') callback = undefined;
      const req = lib.nextReq++;
      const p = perms || {};
      function applyChange(value) {
        if (op === 'request' && value === true) {
          if (Array.isArray(p.permissions)) p.permissions.forEach(function(x) {
            if (typeof x === 'string') permissionSet.add(x);
          });
          if (Array.isArray(p.origins)) p.origins.forEach(function(x) {
            if (typeof x === 'string' && hostPermissions.indexOf(x) < 0) hostPermissions.push(x);
          });
        } else if (op === 'remove' && value === true) {
          if (Array.isArray(p.permissions)) p.permissions.forEach(function(x) {
            if (typeof x === 'string') permissionSet.delete(x);
          });
          if (Array.isArray(p.origins)) p.origins.forEach(function(x) {
            const i = hostPermissions.indexOf(x);
            if (i >= 0) hostPermissions.splice(i, 1);
          });
        }
        return value;
      }
      return new Promise(function(resolve, reject) {
        let payload;
        try {
          payload = JSON.parse(JSON.stringify({t: 'ext_permissions', req: req, ext: extId,
            op: op, fid: currentFrameId(), perms: p}));
        } catch (e) {
          if (callback) { try { callback(undefined); } catch (_) {} }
          reject(e);
          return;
        }
        lib.pending.set(req, {
          resolve: function(value) { resolve(applyChange(value)); },
          reject: reject,
          callback: (typeof callback === 'function') ? function(value) {
            try { callback(applyChange(value)); } catch (_) {}
          } : undefined
        });
        send(payload);
      });
    }
    const permissions = {
      contains: function(p, cb) { return permissionsRequest('contains', p, cb); },
      getAll: function(cb) { return permissionsRequest('getAll', {}, cb); },
      request: function(p, cb) { return permissionsRequest('request', p, cb); },
      remove: function(p, cb) { return permissionsRequest('remove', p, cb); }
    };
    const alarmEvent = createEvent();
    st.alarmListeners = alarmEvent.set;
    const alarms = {
      create: function(name, info, callback) {
        if (name && typeof name === 'object') {
          callback = typeof info === 'function' ? info : callback;
          info = name; name = '';
        }
        if (typeof info === 'function') { callback = info; info = {}; }
        return apiRequest('ext_alarms', 'create',
          {name: name === undefined ? '' : String(name), info: info || {}}, callback);
      },
      get: function(name, callback) {
        if (typeof name === 'function') { callback = name; name = ''; }
        return apiRequest('ext_alarms', 'get', {name: name === undefined ? '' : String(name)}, callback);
      },
      getAll: function(callback) { return apiRequest('ext_alarms', 'getAll', {}, callback); },
      clear: function(name, callback) {
        if (typeof name === 'function') { callback = name; name = ''; }
        return apiRequest('ext_alarms', 'clear', {name: name === undefined ? '' : String(name)}, callback);
      },
      clearAll: function(callback) { return apiRequest('ext_alarms', 'clearAll', {}, callback); },
      onAlarm: alarmEvent.api
    };
    const notifEvents = {
      onClicked: createEvent(), onClosed: createEvent(), onButtonClicked: createEvent(),
      onPermissionLevelChanged: createEvent(), onShowSettings: createEvent()
    };
    st.notificationEvents = notifEvents;
    const notifications = {
      create: function(id, options, callback) {
        if (id && typeof id === 'object') {
          callback = typeof options === 'function' ? options : callback;
          options = id; id = '';
        }
        if (typeof options === 'function') { callback = options; options = {}; }
        return apiRequest('ext_notifications', 'create',
          {id: id === undefined ? '' : String(id), options: options || {}}, callback);
      },
      update: function(id, options, callback) {
        return apiRequest('ext_notifications', 'update',
          {id: String(id || ''), options: options || {}}, callback);
      },
      clear: function(id, callback) {
        return apiRequest('ext_notifications', 'clear', {id: String(id || '')}, callback);
      },
      getAll: function(callback) { return apiRequest('ext_notifications', 'getAll', {}, callback); },
      getPermissionLevel: function(callback) {
        return apiRequest('ext_notifications', 'getPermissionLevel', {}, callback);
      },
      onClicked: notifEvents.onClicked.api,
      onClosed: notifEvents.onClosed.api,
      onButtonClicked: notifEvents.onButtonClicked.api,
      onPermissionLevelChanged: notifEvents.onPermissionLevelChanged.api,
      onShowSettings: notifEvents.onShowSettings.api
    };
    const actionClickedEvent = createEvent();
    st.actionClickListeners = actionClickedEvent.set;
    function actionRequest(op, details, callback) {
      if (typeof callback !== 'function') callback = undefined;
      const req = lib.nextReq++;
      return new Promise(function(resolve, reject) {
        let payload;
        try {
          payload = JSON.parse(JSON.stringify({t: 'ext_action', req: req, ext: extId,
            op: op, fid: currentFrameId(), details: details || {}}));
        } catch (e) {
          if (callback) { try { callback(undefined); } catch (_) {} }
          reject(e);
          return;
        }
        lib.pending.set(req, {resolve: resolve, reject: reject, callback: callback});
        send(payload);
      });
    }
    const actionApi = {
      onClicked: actionClickedEvent.api,
      setTitle: function(details, cb) { return actionRequest('setTitle', details, cb); },
      getTitle: function(details, cb) {
        if (typeof details === 'function') { cb = details; details = {}; }
        return actionRequest('getTitle', details, cb);
      },
      setPopup: function(details, cb) { return actionRequest('setPopup', details, cb); },
      getPopup: function(details, cb) {
        if (typeof details === 'function') { cb = details; details = {}; }
        return actionRequest('getPopup', details, cb);
      },
      setIcon: function(details, cb) { return actionRequest('setIcon', details, cb); },
      setBadgeText: function(details, cb) { return actionRequest('setBadgeText', details, cb); },
      getBadgeText: function(details, cb) {
        if (typeof details === 'function') { cb = details; details = {}; }
        return actionRequest('getBadgeText', details, cb);
      },
      setBadgeBackgroundColor: function(details, cb) { return actionRequest('setBadgeBackgroundColor', details, cb); },
      getBadgeBackgroundColor: function(details, cb) {
        if (typeof details === 'function') { cb = details; details = {}; }
        return actionRequest('getBadgeBackgroundColor', details, cb);
      },
      enable: function(tabId, cb) {
        if (typeof tabId === 'function') { cb = tabId; tabId = undefined; }
        return actionRequest('enable', tabId === undefined ? {} : {tabId: tabId}, cb);
      },
      disable: function(tabId, cb) {
        if (typeof tabId === 'function') { cb = tabId; tabId = undefined; }
        return actionRequest('disable', tabId === undefined ? {} : {tabId: tabId}, cb);
      },
      isEnabled: function(tabId, cb) {
        if (typeof tabId === 'function') { cb = tabId; tabId = undefined; }
        return actionRequest('isEnabled', tabId === undefined ? {} : {tabId: tabId}, cb);
      }
    };
    const cmClickedEvent = createEvent();
    st.contextMenuClickListeners = cmClickedEvent.set;
    const contextMenus = {
      create: function(createProperties, callback) {
        return apiRequest('ext_context_menus', 'create', {props: createProperties || {}}, callback);
      },
      update: function(id, updateProperties, callback) {
        return apiRequest('ext_context_menus', 'update',
          {id: String(id), props: updateProperties || {}}, callback);
      },
      remove: function(id, callback) {
        return apiRequest('ext_context_menus', 'remove', {id: String(id)}, callback);
      },
      removeAll: function(callback) {
        return apiRequest('ext_context_menus', 'removeAll', {}, callback);
      },
      onClicked: cmClickedEvent.api,
      ACTION_MENU_TOP_LEVEL_LIMIT: 6,
      ContextType: {ALL: 'all', PAGE: 'page', SELECTION: 'selection', LINK: 'link',
                    EDITABLE: 'editable', IMAGE: 'image', VIDEO: 'video', AUDIO: 'audio',
                    FRAME: 'frame', LAUNCHER: 'launcher', BROWSER_ACTION: 'browser_action',
                    PAGE_ACTION: 'page_action', ACTION: 'action'}
    };
    const chromeObj = {
      runtime: rt,
      tabs: tabs,
      windows: windows,
      permissions: permissions,
      i18n: {
        getMessage: function() { return ''; },
        getUILanguage: function() { return (typeof navigator !== 'undefined' && navigator.language) || 'en-US'; }
      }
    };
    function defineGatedApi(name, value, allowed) {
      Object.defineProperty(chromeObj, name, {
        enumerable: true, configurable: true,
        get: function() { return allowed() ? value : undefined; }
      });
    }
    defineGatedApi('storage', storage, function() { return hasPermission('storage'); });
    defineGatedApi('scripting', scripting, function() { return hasPermission('scripting'); });
    defineGatedApi('declarativeNetRequest', dnr, function() {
      return hasPermission('declarativeNetRequest') || hasPermission('declarativeNetRequestWithHostAccess');
    });
    defineGatedApi('webRequest', webRequest, function() {
      return hasPermission('webRequest') || hasPermission('webRequestBlocking');
    });
    defineGatedApi('alarms', alarms, function() { return hasPermission('alarms'); });
    defineGatedApi('notifications', notifications, function() { return hasPermission('notifications'); });
    defineGatedApi('contextMenus', contextMenus, function() { return hasPermission('contextMenus'); });
    if (manifest.action && typeof manifest.action === 'object') chromeObj.action = actionApi;
    st.chrome = chromeObj;
    lib.states[extId] = st;
    return chromeObj;
  };
  window.__wv2_ext_dispatch = function(extId, dispatchId, msgJson, senderJson) {
    const st = lib.states[extId];
    if (!st) {
      if (!isolatedMode) { relayHostCall('dispatch', [extId, dispatchId, msgJson, senderJson]); return; }
      send({t: 'ext_response', ext: extId, replyTo: dispatchId, has: false}); return;
    }
    let msg, sender;
    try { msg = JSON.parse(msgJson); sender = JSON.parse(senderJson); }
    catch (e) { send({t: 'ext_response', ext: extId, replyTo: dispatchId, has: false}); return; }
    let responded = false, asyncPending = false;
    function respond(value, hasValue) {
      if (responded) return;
      responded = true;
      const payload = {t: 'ext_response', ext: extId, replyTo: dispatchId, has: hasValue !== false};
      if (hasValue !== false) payload.value = value;
      try {
        const checked = JSON.parse(JSON.stringify(payload));
        send(checked);
      } catch (e) {
        send({t: 'ext_response', ext: extId, replyTo: dispatchId, has: false});
      }
    }
    const listeners = Array.from(st.msgListeners);
    for (const fn of listeners) {
      let ret;
      try { ret = fn(msg, sender, function(v) { respond(v, true); }); }
      catch (e) { try { console.error('WV2 extension listener error:', e); } catch (_) {} }
      if (responded) break;
      if (ret === true) asyncPending = true;
      else if (ret && typeof ret.then === 'function') {
        asyncPending = true;
        ret.then(function(v) { respond(v, true); }, function() { respond(undefined, false); });
      }
    }
    if (!responded && !asyncPending) respond(undefined, false);
  };
  window.__wv2_ext_resolve = function(req, has, valueJson) {
    const entry = lib.pending.get(req);
    if (!entry) { if (!isolatedMode) relayHostCall('resolve', [req, has, valueJson]); return; }
    lib.pending.delete(req);
    let value;
    if (has) {
      try { value = (valueJson === 'undefined') ? undefined : JSON.parse(valueJson); }
      catch (e) { value = undefined; }
    } else value = undefined;
    if (entry.callback) { try { entry.callback(value); } catch (e) { try { console.error(e); } catch (_) {} } }
    entry.resolve(value);
  };
  window.__wv2_ext_reject = function(req, errorMessage) {
    const entry = lib.pending.get(req);
    if (!entry) { if (!isolatedMode) relayHostCall('reject', [req, errorMessage]); return; }
    lib.pending.delete(req);
    const err = new Error(errorMessage || 'script error');
    if (entry.callback) {
      try { entry.callback(undefined); } catch (e) {}
      entry.resolve(undefined);
    } else {
      entry.reject(err);
    }
  };
  window.__wv2_ext_storage_result = function(req, ok, valueJson, error) {
    const entry = lib.storagePending.get(req);
    if (!entry) { if (!isolatedMode) relayHostCall('storage_result', [req, ok, valueJson, error]); return; }
    lib.storagePending.delete(req);
    let value;
    if (ok) {
      try { value = (valueJson === 'undefined') ? undefined : JSON.parse(valueJson); }
      catch (e) { value = undefined; }
      if (entry.op !== 'get') value = undefined;
    } else {
      const err = new Error(error || 'storage error');
      if (entry.callback) { try { entry.callback(undefined); } catch (e) {} }
      entry.reject(err);
      return;
    }
    if (entry.callback) { try { entry.callback(value); } catch (e) { try { console.error(e); } catch (_) {} } }
    entry.resolve(value);
  };
  window.__wv2_ext_storage_changed = function(extId, area, changesJson) {
    const st = lib.states[extId];
    if (!st) { if (!isolatedMode) relayHostCall('storage_changed', [extId, area, changesJson]); return; }
    let changes;
    try { changes = JSON.parse(changesJson); } catch (e) { return; }
    const list = Array.from(st.storageListeners);
    for (const fn of list) {
      try { fn(changes, area); } catch (e) { try { console.error('WV2 storage listener error:', e); } catch (_) {} }
    }
    const areaSet = st.areaEvents[area];
    if (areaSet) {
      for (const fn of Array.from(areaSet)) {
        try { fn(changes); } catch (e) {}
      }
    }
  };
  window.__wv2_ext_port_ack = function(req, ok, portId) {
    const entry = lib.connectingPorts.get(req);
    if (!entry) { if (!isolatedMode) relayHostCall('port_ack', [req, ok, portId]); return; }
    lib.connectingPorts.delete(req);
    if (!ok) {
      entry.box.state.open = false;
      for (const fn of Array.from(entry.box.discSet)) {
        try { fn(entry.box.port); } catch (e) {}
      }
      return;
    }
    entry.box.state.hostId = String(portId);
    lib.ports.set(String(portId), entry.box);
    const queued = entry.box.state.queued;
    entry.box.state.queued = [];
    for (const m of queued) {
      send({t: 'ext_port_post', ext: entry.st.extId, portId: entry.box.state.hostId, msg: m,
            fid: currentFrameId()});
    }
    send({t: 'ext_port_ready', ext: entry.st.extId, portId: entry.box.state.hostId,
          fid: currentFrameId()});
  };
  window.__wv2_ext_port_open = function(portId, extId, name, senderJson) {
    const st = lib.states[extId];
    if (!st) { if (!isolatedMode) relayHostCall('port_open', [portId, extId, name, senderJson]); return; }
    const box = makePortObject(st, name, null);
    let sender;
    try { sender = JSON.parse(senderJson); } catch (e) { sender = {}; }
    box.port.sender = sender;
    box.state.hostId = String(portId);
    lib.ports.set(String(portId), box);
    send({t: 'ext_port_ready', ext: extId, portId: String(portId), fid: currentFrameId()});
    const listeners = Array.from(st.connectListeners);
    for (const fn of listeners) {
      try { fn(box.port); } catch (e) { try { console.error('WV2 onConnect error:', e); } catch (_) {} }
    }
  };
  window.__wv2_ext_port_deliver = function(portId, msgJson) {
    const entry = lib.ports.get(String(portId));
    if (!entry || !entry.state.open) {
      if (!entry && !isolatedMode) relayHostCall('port_deliver', [portId, msgJson]);
      return;
    }
    let msg;
    try { msg = JSON.parse(msgJson); } catch (e) { return; }
    for (const fn of Array.from(entry.msgSet)) {
      try { fn(msg, entry.port); } catch (e) { try { console.error('WV2 port listener error:', e); } catch (_) {} }
    }
  };
  window.__wv2_ext_port_disconnect = function(portId) {
    const key = String(portId);
    const entry = lib.ports.get(key);
    if (!entry) { if (!isolatedMode) relayHostCall('port_disconnect', [portId]); return; }
    entry.state.open = false;
    lib.ports.delete(key);
    for (const fn of Array.from(entry.discSet)) {
      try { fn(entry.port); } catch (e) {}
    }
  };
  window.__wv2_ext_permissions_changed = function(extId, permissionsJson, originsJson) {
    const st = lib.states[extId];
    if (!st) {
      if (!isolatedMode) relayHostCall('permissions_changed', [extId, permissionsJson, originsJson]);
      return;
    }
    let perms = permissionsJson, origins = originsJson;
    if (typeof perms === 'string') { try { perms = JSON.parse(perms); } catch (e) { perms = []; } }
    if (typeof origins === 'string') { try { origins = JSON.parse(origins); } catch (e) { origins = []; } }
    if (st.permissionSet) {
      st.permissionSet.clear();
      (Array.isArray(perms) ? perms : []).forEach(function(p) {
        if (typeof p === 'string') st.permissionSet.add(p);
      });
    }
    if (st.hostPermissions) {
      st.hostPermissions.length = 0;
      (Array.isArray(origins) ? origins : []).forEach(function(o) {
        if (typeof o === 'string' && st.hostPermissions.indexOf(o) < 0) st.hostPermissions.push(o);
      });
    }
  };
  window.__wv2_ext_context_menu_clicked = function(extId, infoJson, tabJson) {
    const st = lib.states[extId];
    if (!st) {
      if (!isolatedMode) relayHostCall('context_menu_clicked', [extId, infoJson, tabJson]);
      return;
    }
    let info, tab = {};
    try { info = JSON.parse(infoJson); } catch (e) { return; }
    try { tab = JSON.parse(tabJson); } catch (e) { tab = {}; }
    const listeners = st.contextMenuClickListeners;
    if (!listeners) return;
    for (const fn of Array.from(listeners)) {
      try { fn(info, tab); } catch (e) { try { console.error('WV2 contextMenus listener error:', e); } catch (_) {} }
    }
  };
  window.__wv2_ext_action_clicked = function(extId, tabJson) {
    const st = lib.states[extId];
    if (!st) {
      if (!isolatedMode) relayHostCall('action_clicked', [extId, tabJson]);
      return;
    }
    let tab = null;
    try { tab = JSON.parse(tabJson); } catch (e) { tab = null; }
    const set = st.actionClickListeners;
    if (!set) return;
    for (const fn of Array.from(set)) {
      try { fn(tab); } catch (e) { try { console.error('WV2 action listener error:', e); } catch (_) {} }
    }
  };
  window.__wv2_ext_notification_event = function(extId, eventName, notificationId, arg, byUser) {
    const st = lib.states[extId];
    if (!st) {
      if (!isolatedMode) relayHostCall('notification_event', [extId, eventName, notificationId, arg, byUser]);
      return;
    }
    const ev = st.notificationEvents && st.notificationEvents[eventName];
    if (!ev) return;
    for (const fn of Array.from(ev.set)) {
      try {
        if (eventName === 'onClosed') fn(notificationId, !!byUser);
        else if (eventName === 'onButtonClicked') fn(notificationId, Number(arg) || 0);
        else fn(notificationId);
      } catch (e) { try { console.error('WV2 notification listener error:', e); } catch (_) {} }
    }
  };
  window.__wv2_ext_wr_event = function(extId, eventName, detailsJson) {
    const st = lib.states[extId];
    if (!st) { if (!isolatedMode) relayHostCall('wr_event', [extId, eventName, detailsJson]); return; }
    const ev = st.webRequestEvents && st.webRequestEvents[eventName];
    if (!ev) return;
    if (st.hasPermission && !st.hasPermission('webRequest') && !st.hasPermission('webRequestBlocking')) return;
    let details;
    try { details = JSON.parse(detailsJson); } catch (e) { return; }
    if (st.hostAllowsUrl && details.url && !st.hostAllowsUrl(details.url)) return;
    for (const entry of Array.from(ev.listeners)) {
      if (!webRequestFilterMatches(entry.filter, details)) continue;
      try { entry.fn(details); } catch (e) { try { console.error('WV2 webRequest listener error:', e); } catch (_) {} }
    }
  };
  window.__wv2_ext_wr_block_event = function(extId, eventName, detailsJson, blockId) {
    function sendDecision(payload) {
      try {
        const msg = Object.assign({t: 'ext_wr_block_decision', ext: extId, blockId: blockId}, payload || {});
        send(msg);
      } catch (e) {}
    }
    const st = lib.states[extId];
    if (!st) {
      if (!isolatedMode) relayHostCall('wr_block_event', [extId, eventName, detailsJson, blockId]);
      else sendDecision({has: false});
      return;
    }
    let details;
    try { details = JSON.parse(detailsJson); } catch (e) { sendDecision({has: false}); return; }
    const ev = st.webRequestEvents && st.webRequestEvents[eventName];
    if (!ev) { sendDecision({has: false}); return; }
    let cancel = false, redirectUrl = '', requestHeaders = null, responseHeaders = null;
    let authCredentials = null, pending = 0, finished = false;
    function apply(ret) {
      if (!ret || typeof ret !== 'object') return;
      if (ret.cancel === true) cancel = true;
      if (typeof ret.redirectUrl === 'string' && ret.redirectUrl) redirectUrl = ret.redirectUrl;
      if (Array.isArray(ret.requestHeaders)) requestHeaders = ret.requestHeaders;
      if (Array.isArray(ret.responseHeaders)) responseHeaders = ret.responseHeaders;
      if (ret.authCredentials && typeof ret.authCredentials === 'object') {
        authCredentials = {
          username: String(ret.authCredentials.username == null ? '' : ret.authCredentials.username),
          password: String(ret.authCredentials.password == null ? '' : ret.authCredentials.password)
        };
      }
    }
    function finish() {
      if (finished || pending > 0) return;
      finished = true;
      const payload = {has: true, cancel: cancel};
      if (redirectUrl) payload.redirectUrl = redirectUrl;
      if (requestHeaders) payload.requestHeaders = requestHeaders;
      if (responseHeaders) payload.responseHeaders = responseHeaders;
      if (authCredentials) { payload.authCredentials = authCredentials; payload.authSet = true; }
      sendDecision(payload);
    }
    for (const entry of Array.from(ev.listeners)) {
      if (!webRequestFilterMatches(entry.filter, details)) continue;
      if (entry.blocking && entry.fn.length >= 2) {
        pending++;
        let callbackCalled = false;
        const cb = function(v) {
          if (callbackCalled) return;
          callbackCalled = true;
          apply(v);
          pending--;
          finish();
        };
        let ret;
        try { ret = entry.fn(details, cb); }
        catch (e) { try { console.error('WV2 webRequest listener error:', e); } catch (_) {} }
        if (!callbackCalled) {
          if (ret && typeof ret.then === 'function') {
            ret.then(function(v) { if (!callbackCalled) { callbackCalled = true; apply(v); pending--; finish(); } },
                     function() { if (!callbackCalled) { callbackCalled = true; pending--; finish(); } });
          } else if (ret !== undefined) {
            callbackCalled = true;
            apply(ret);
            pending--;
            finish();
          } else {
            setTimeout(function() {
              if (!callbackCalled) { callbackCalled = true; pending--; finish(); }
            }, 50);
          }
        }
        continue;
      }
      let ret;
      try { ret = entry.fn(details); }
      catch (e) { try { console.error('WV2 webRequest listener error:', e); } catch (_) {} continue; }
      if (entry.blocking && ret && typeof ret.then === 'function') {
        pending++;
        ret.then(function(v) { apply(v); pending--; finish(); },
                 function() { pending--; finish(); });
      } else if (entry.blocking) {
        apply(ret);
      }
    }
    finish();
  };
  window.__wv2_ext_alarm_fire = function(extId, alarmJson) {
    const st = lib.states[extId];
    if (!st) { if (!isolatedMode) relayHostCall('alarm_fire', [extId, alarmJson]); return; }
    let alarm;
    try { alarm = JSON.parse(alarmJson); } catch (e) { return; }
    for (const fn of Array.from(st.alarmListeners || [])) {
      try { fn(alarm); } catch (e) { try { console.error('WV2 alarm listener error:', e); } catch (_) {} }
    }
  };
  window.__wv2_ext_fire_installed = function(extId) {
    const st = lib.states[extId];
    if (!st) { if (!isolatedMode) relayHostCall('fire_installed', [extId]); return; }
    const details = {reason: 'install'};
    for (const fn of Array.from(st.onInstalled)) { try { fn(details); } catch (e) {} }
  };
})();)JS";
}

static std::string bootstrap_script(const View* view) {
  std::string names = "[";
  for (size_t i = 0; i < view->host_objects.size(); i++) {
    if (i) names += ",";
    names += json_quote(view->host_objects[i]);
  }
  names += "]";
  std::string rules;
  // IsBuiltInErrorPageEnabled FALSE: Chromium's error page stays empty
  if (!view->error_page)
    rules += R"JS((() => {
  if (location.protocol !== 'chrome-error:') return;
  const sheet = new CSSStyleSheet();
  sheet.replaceSync(':root { display: none !important; }');
  document.adoptedStyleSheets = [sheet];
  document.addEventListener('DOMContentLoaded', () => {
    const page = document.implementation.createHTMLDocument('');
    page.title = '';
    page.querySelector('title')?.remove();
    document.replaceChild(document.adoptNode(page.documentElement), document.documentElement);
    document.adoptedStyleSheets = [];
  });
})();
)JS";
  // IsPinchZoomEnabled FALSE: what the page's root does not allow, nothing in it can
  if (!view->pinch_zoom)
    rules += R"JS((() => {
  const add = () => {
    const sheet = new CSSStyleSheet();
    sheet.replaceSync(':root { touch-action: pan-x pan-y !important; }');
    document.adoptedStyleSheets = [...document.adoptedStyleSheets, sheet];
  };
  try { add(); } catch (_) {}
})();
)JS";
  // chrome.webview as WebView2 has it: host object proxies whose methods return
  // promises, postMessage and message events, unknown host objects are undefined.
  return rules + R"JS((() => {
  // Host objects added in quick succession can leave several versions of this script
  // registered; they run oldest first, so a later one only updates the names.
  const topLevel = (() => { try { return window === window.top; } catch (_) { return false; } })();
  if (window.chrome && window.chrome.webview) {
    if (window.__wv2) {
      if (topLevel) window.__wv2.names()JS" + names + R"JS();
      window.__wv2.settings()JS" + (view->web_messages ? "true" : "false") + R"JS();
    }
    return;
  }
  const binding = window.__wv2_binding;
  if (!binding) return;
  delete window.__wv2_binding;
  // the host's token for this frame, sent back from this frame's own script context
  Object.defineProperty(window, '__wv2_hello', {value: (n) => {
    try { binding(JSON.stringify({t: 'hello', n: String(n)})); } catch (_) {}
  }});
  )JS" + extension_runtime_js() + R"JS(
  window.__wv2_ext_install((payload) => binding(JSON.stringify(payload)));
  )JS" + extension_fetch_rewrite_js() + R"JS(
  )JS" + R"JS(
  // the WebView's host objects are the top-level document's; an iframe's come from its frame
  const names = new Set(topLevel ? )JS" + names + R"JS( : []);
  const viewId = )JS" + std::to_string(view->id) + R"JS(;
  let webMessagesEnabled = )JS" + (view->web_messages ? "true" : "false") + R"JS(;
  const pending = new Map();
  let next = 1;
  const call = (o, m, a) => new Promise((resolve, reject) => {
    const id = next++;
    pending.set(id, {resolve, reject});
    binding(JSON.stringify({t: 'call', id, o, m, a, fid: window.__wv2_frame_id || 0}));
  });
  // Host object proxies as WebView2 has them: a member is a function proxy; calling it calls
  // the method, awaiting it reads the property, assigning to it writes the property, and a
  // member of a member reads the first and goes on from its value.
  const options = {
    forceLocalProperties: ['constructor', 'prototype', 'toString', 'toLocaleString', 'valueOf',
                           'hasOwnProperty', 'isPrototypeOf', 'propertyIsEnumerable', 'apply', 'bind',
                           'call', 'toJSON', 'Symbol(Symbol.toPrimitive)', 'Symbol(Symbol.toStringTag)'],
    log: () => {},
    shouldSerializeDates: false,
    defaultSyncProxy: false,
    forceAsyncMethodMatches: [/Async$/],
    ignoreMemberNotFoundError: false,
    shouldPassTypedArraysAsArrays: false,
  };
  const isLocal = (k) => options.forceLocalProperties.includes(typeof k === 'string' ? k : String(k));
  // host object proxies the page holds, so that passing one back gives the application its object
  const proxyNames = new WeakMap();
  // functions the application holds: one id per function, counted each time it is sent, so
  // that it stays until the application has let go of each
  // Ids start with a random key for this document: an application may still hold an earlier
  // document's function, and calling or releasing it must not reach one of this document's.
  const functionIds = new WeakMap(), functions = new Map(), functionSent = new Map();
  const functionKey = Array.from(crypto.getRandomValues(new Uint32Array(2)),
                                 (n) => n.toString(16).padStart(8, '0')).join('');
  let nextFunction = 1;
  const functionId = (f) => {
    let id = functionIds.get(f);
    if (!id) {
      id = functionKey + '-' + (nextFunction++);
      functionIds.set(f, id);
      functions.set(id, f);
    }
    functionSent.set(id, (functionSent.get(id) || 0) + 1);
    return id;
  };
  const toArg = (x, seen) => {
    if (x === null || (typeof x !== 'object' && typeof x !== 'function')) return x;
    const name = proxyNames.get(x);
    if (name !== undefined) return {__wv2_host_object__: name};
    // as in WebView2, the application gets a function as an object it can call
    if (typeof x === 'function') return {__wv2_js_function__: functionId(x)};
    if (x instanceof Date) return options.shouldSerializeDates ? x.toISOString() : x;
    if (ArrayBuffer.isView(x) && !(x instanceof DataView)) {
      if (options.shouldPassTypedArraysAsArrays) return Array.from(x);
      const o = {};
      for (let i = 0; i < x.length; i++) o[i] = x[i];
      return o;
    }
    if (seen.has(x)) return undefined;
    seen.add(x);
    let r;
    if (Array.isArray(x)) r = x.map((v) => toArg(v, seen));
    else {
      r = {};
      for (const k of Object.keys(x)) r[k] = toArg(x[k], seen);
    }
    seen.delete(x);
    return r;
  };
  const toArgs = (a) => a.map((x) => toArg(x, new Set()));
  const GET = '\u0001g', SET = '\u0001s';
  const memberOf = (value, k) => (value === null || value === undefined) ? undefined : value[k];
  // a member as it is read: the application's object tells that it is a method, which gives a function
  const isMethod = (v) => !!v && typeof v === 'object' && v.__wv2_method__ === true;
  // names the proxy p in a function of its object, which the page may have no other proxy of: while there is
  // one, the application's object stays (see returned)
  const holding = (p, r) => r;
  const read = (o, m, p) => call(o, GET + m, []).then((v) =>
    isMethod(v) ? ((...a) => holding(p, call(o, m, toArgs(a)))).bind() : v);
  // a member reached through a promise of its owner
  const chained = (owner, k) => new Proxy(function() {}, {
    get: (t, m) => {
      if (m === 'then') { const p = owner.then((v) => memberOf(v, k)); return p.then.bind(p); }
      if (typeof m !== 'string' || isLocal(m)) return Reflect.get(t, m);
      return chained(owner.then((v) => memberOf(v, k)), m);
    },
    apply: (t, self, a) => owner.then((v) => {
      const f = memberOf(v, k);
      if (typeof f !== 'function') throw new TypeError(k + ' is not a function');
      return f(...a);
    }),
  });
  const memberProxy = (o, m, p) => new Proxy(function() {}, {
    get: (t, k) => {
      if (k === 'then') { const r = read(o, m, p); return r.then.bind(r); }
      if (typeof k !== 'string' || isLocal(k)) return Reflect.get(t, k);
      return chained(read(o, m, p), k);
    },
    set: (t, k, v) => {
      if (typeof k !== 'string' || isLocal(k)) return Reflect.set(t, k, v);
      call(o, GET + m, []).then((owner) => { if (owner) owner[k] = v; }).catch(() => {});
      return true;
    },
    apply: (t, self, a) => holding(p, call(o, m, toArgs(a))),
  });
  const proxyFor = (o) => remember(o, new Proxy(function() {}, {
    get: (t, m, p) => {
      if (m === 'then' || typeof m !== 'string') return undefined;
      if (isLocal(m)) return Reflect.get(t, m);
      if (options.defaultSyncProxy && syncCall) return syncMember(o, m, p);
      return memberProxy(o, m, p);
    },
    set: (t, m, v) => {
      if (typeof m !== 'string') return false;
      call(o, SET + m, toArgs([v])).catch((e) => { try { options.log('set ' + m + ' failed: ' + e.message); } catch (_) {} });
      return true;
    },
  }));
  // synchronous proxies block the page until the application answers, like WebView2's
  const syncCall = window.__wv2_hostSync;
  delete window.__wv2_hostSync;
  const syncInvoke = (o, m, a) => {
    if (!syncCall) throw new Error('synchronous host object calls are not available');
    const r = JSON.parse(syncCall(viewId, o, m, JSON.stringify(toArgs(a))));
    if (!r.ok) throw new Error(r.v);
    return revive(r.v, true);
  };
  const syncMember = (o, m, p) => {
    const r = JSON.parse(syncCall(viewId, o, GET + m, '[]'));
    if (!r.ok) throw new Error(r.v);
    return isMethod(r.v) ? ((...a) => holding(p, syncInvoke(o, m, a))).bind() : revive(r.v, true);
  };
  const remember = (o, p) => { proxyNames.set(p, o); return p; };
  // an object the application returned ("@" name) stays alive in the application while the
  // page holds a proxy of it: once the page holds none, it is let go, with the times its name
  // came, so that a name on its way meanwhile keeps the object
  const received = new Map(), live = new Map();
  const letGo = new FinalizationRegistry((o) => {
    const n = (live.get(o) || 1) - 1;
    if (n > 0) { live.set(o, n); return; }
    live.delete(o);
    const count = received.get(o) || 0;
    received.delete(o);
    if (count) binding(JSON.stringify({t: 'call', id: 0, o, m: '\u0001r', a: [count], fid: window.__wv2_frame_id || 0}));
  });
  const returned = (o, p) => {
    if (o[0] !== '@') return p;
    received.set(o, (received.get(o) || 0) + 1);
    live.set(o, (live.get(o) || 0) + 1);
    letGo.register(p, o);
    return p;
  };
  const syncProxyFor = (o) => remember(o, new Proxy(function() {}, {
    get: (t, m, p) => (m === 'then' || typeof m !== 'string') ? undefined
                 : isLocal(m) ? Reflect.get(t, m) : syncMember(o, m, p),
    set: (t, m, v) => { if (typeof m !== 'string') return false; syncInvoke(o, SET + m, [v]); return true; },
  }));
  const revive = (v, sync) => {
    if (Array.isArray(v)) return v.map((x) => revive(x, sync));
    if (v && typeof v === 'object') {
      if (typeof v.__wv2_host_object__ === 'string')
        return returned(v.__wv2_host_object__,
                        sync ? syncProxyFor(v.__wv2_host_object__) : proxyFor(v.__wv2_host_object__));
      for (const k of Object.keys(v)) v[k] = revive(v[k], sync);
    }
    return v;
  };
  const sync = new Proxy(function() {}, {get: (t, n) =>
    (typeof n === 'string' && names.has(n)) ? syncProxyFor(n) : undefined});
  const asyncRoot = new Proxy({}, {get: (t, n) =>
    (typeof n === 'string' && names.has(n)) ? proxyFor(n) : undefined});
  const hostObjects = new Proxy(function() {}, {get: (t, n) => {
    if (n === 'sync') return sync;
    if (n === 'async') return asyncRoot;
    if (n === 'options') return options;
    if (n === 'cleanupSome') return () => {};
    // like WebView2, any name gives a proxy; calls fail if the application didn't add it
    return typeof n === 'string' ? proxyFor(n) : undefined;
  }});
  const listeners = new Set();
  const sharedListeners = new Set();
  const webview = {
    hostObjects,
    postMessage: (d) => {
      if (!webMessagesEnabled) throw new Error('chrome.webview.postMessage is disabled (IsWebMessageEnabled is false)');
      binding(JSON.stringify({t: 'msg', d, fid: window.__wv2_frame_id || 0}));
    },
    addEventListener: (type, f) => {
      if (type === 'message') listeners.add(f);
      else if (type === 'sharedbufferreceived') sharedListeners.add(f);
    },
    removeEventListener: (type, f) => {
      if (type === 'message') listeners.delete(f);
      else if (type === 'sharedbufferreceived') sharedListeners.delete(f);
    },
    // the page is done with a shared buffer: its memory is unmapped, and the buffer emptied
    releaseBuffer: (buffer) => {
      if (window.__wv2_nativeSharedRelease) window.__wv2_nativeSharedRelease(buffer);
    },
  };
  // FileSystemHandle objects of PostWebMessageAsJsonWithAdditionalObjects: file access goes
  // through __wv2_fs, which only opens paths the application granted (by token)
  const nativeFs = window.__wv2_fs;
  const fsCall = (...a) => {
    try { return nativeFs(...a); }
    catch (e) {
      const m = String(e && e.message || e), i = m.indexOf(':');
      throw new DOMException(i > 0 ? m.slice(i + 1).trim() : m, i > 0 ? m.slice(0, i) : 'InvalidStateError');
    }
  };
  const fsName = (n) => {
    n = String(n);
    if (!n || n === '.' || n === '..' || n.includes('/') || n.includes('\\'))
      throw new TypeError('Name is not allowed.');
    return n;
  };
  const fsBytes = async (d) => {
    if (typeof d === 'string') return new TextEncoder().encode(d);
    if (d instanceof ArrayBuffer) return new Uint8Array(d);
    if (ArrayBuffer.isView(d)) return new Uint8Array(d.buffer, d.byteOffset, d.byteLength);
    if (d instanceof Blob) return new Uint8Array(await d.arrayBuffer());
    throw new TypeError('Unsupported data type.');
  };
  // outside secure contexts the browser defines no handle classes: ours, for instanceof
  const fsClass = (name, base) => {
    if (typeof window[name] !== 'function') {
      const C = function () { throw new TypeError('Illegal constructor'); };
      if (base) C.prototype = Object.create(base.prototype, {constructor: {value: C, writable: true, configurable: true}});
      Object.defineProperty(C, 'name', {value: name});
      Object.defineProperty(window, name, {value: C, writable: true, configurable: true});
    }
    return window[name];
  };
  const fsHandle = (kind, name, token, rel, rw) => {
    const base = fsClass('FileSystemHandle', null);
    const ctor = kind === 'file' ? fsClass('FileSystemFileHandle', base) : fsClass('FileSystemDirectoryHandle', base);
    const h = Object.create(ctor.prototype);
    const def = (k, v) => Object.defineProperty(h, k, {value: v, enumerable: false});
    const id = token + '/' + rel;
    const child = (n) => (rel ? rel + '/' : '') + n;
    def('kind', kind);
    def('name', name);
    def('__wv2fs', id);
    def('queryPermission', async (d) => (d && d.mode === 'readwrite' && !rw) ? 'prompt' : 'granted');
    def('requestPermission', async (d) => (d && d.mode === 'readwrite' && !rw) ? 'denied' : 'granted');
    def('isSameEntry', async (o) => !!o && o.__wv2fs === id);
    if (kind === 'file') {
      def('getFile', async () => {
        const st = fsCall('stat', token, rel);
        if (!st.exists) throw new DOMException('A requested file or directory could not be found.', 'NotFoundError');
        if (st.dir) throw new DOMException('The path is a directory.', 'TypeMismatchError');
        return new File([fsCall('read', token, rel)], name, {lastModified: st.mtime});
      });
      def('createWritable', async (opts) => {
        if (!rw) throw new DOMException('Write permission was not granted.', 'NotAllowedError');
        let data = new Uint8Array(0), pos = 0, closed = false;
        if (opts && opts.keepExistingData) {
          const st = fsCall('stat', token, rel);
          if (st.exists && !st.dir) data = new Uint8Array(fsCall('read', token, rel));
        }
        const put = (bytes, at) => {
          const end = at + bytes.length;
          if (end > data.length) { const n = new Uint8Array(end); n.set(data); data = n; }
          data.set(bytes, at);
          pos = end;
        };
        const doWrite = async (chunk) => {
          if (closed) throw new TypeError('The stream is closed.');
          if (chunk && typeof chunk === 'object' && typeof chunk.type === 'string' &&
              !(chunk instanceof Blob) && !ArrayBuffer.isView(chunk) && !(chunk instanceof ArrayBuffer)) {
            if (chunk.type === 'seek') { pos = chunk.position; return; }
            if (chunk.type === 'truncate') {
              const n = new Uint8Array(chunk.size); n.set(data.subarray(0, Math.min(data.length, chunk.size)));
              data = n; if (pos > chunk.size) pos = chunk.size; return;
            }
            put(await fsBytes(chunk.data), chunk.position != null ? chunk.position : pos);
            return;
          }
          put(await fsBytes(chunk), pos);
        };
        const commit = async () => {
          if (closed) return;
          closed = true;
          fsCall('write', token, rel, data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength));
        };
        const stream = new WritableStream({write: doWrite, close: commit, abort: () => { closed = true; }});
        Object.defineProperty(stream, 'write', {value: (c) => doWrite(c)});
        Object.defineProperty(stream, 'seek', {value: async (p) => doWrite({type: 'seek', position: p})});
        Object.defineProperty(stream, 'truncate', {value: async (s) => doWrite({type: 'truncate', size: s})});
        Object.defineProperty(stream, 'close', {value: commit});
        return stream;
      });
    } else {
      const entry = (n, isDir) => fsHandle(isDir ? 'directory' : 'file', n, token, child(n), rw);
      def('getFileHandle', async (n, o) => {
        n = fsName(n);
        const st = fsCall('stat', token, child(n));
        if (st.exists && st.dir) throw new DOMException('The path is a directory.', 'TypeMismatchError');
        if (!st.exists) {
          if (!(o && o.create)) throw new DOMException('A requested file or directory could not be found.', 'NotFoundError');
          fsCall('touch', token, child(n));
        }
        return entry(n, false);
      });
      def('getDirectoryHandle', async (n, o) => {
        n = fsName(n);
        const st = fsCall('stat', token, child(n));
        if (st.exists && !st.dir) throw new DOMException('The path is a file.', 'TypeMismatchError');
        if (!st.exists) {
          if (!(o && o.create)) throw new DOMException('A requested file or directory could not be found.', 'NotFoundError');
          fsCall('mkdir', token, child(n));
        }
        return entry(n, true);
      });
      def('removeEntry', async (n, o) => { fsCall('remove', token, child(fsName(n)), !!(o && o.recursive)); });
      def('resolve', async (o) => {
        if (!o || typeof o.__wv2fs !== 'string') return null;
        const prefix = id === token + '/' ? token + '/' : id + '/';
        if (o.__wv2fs === id) return [];
        if (!o.__wv2fs.startsWith(prefix)) return null;
        return o.__wv2fs.slice(prefix.length).split('/');
      });
      const list = () => fsCall('list', token, rel);
      def('entries', async function* () { for (const [n, d] of list()) yield [n, entry(n, d)]; });
      def('keys', async function* () { for (const [n] of list()) yield n; });
      def('values', async function* () { for (const [n, d] of list()) yield entry(n, d); });
      def(Symbol.asyncIterator, h.entries);
    }
    return h;
  };
  Object.defineProperty(window, '__wv2', {value: {
    dispatchWithObjects: (data, descs) => {
      const additionalObjects = descs.map((d) => d ? fsHandle(d.kind, d.name, d.token, '', !!d.rw) : null);
      listeners.forEach((f) => f({data, source: webview, additionalObjects}));
    },
    callFunction: (id, args) => {
      const f = functions.get(id);
      if (!f) return;
      try {
        f(...revive(args, false));
      } catch (e) {
        setTimeout(() => { throw e; });   // reported as the page's own error
      }
    },
    releaseFunction: (id) => {
      const n = (functionSent.get(id) || 1) - 1;
      if (n > 0) { functionSent.set(id, n); return; }
      const f = functions.get(id);
      functions.delete(id);
      functionSent.delete(id);
      if (f) functionIds.delete(f);
    },
    heldFunctions: () => functions.size,   // for tests: functions the application may still hold
    resolve: (id, ok, value) => {
      const p = pending.get(id);
      if (!p) return;
      pending.delete(id);
      if (ok) p.resolve(revive(value, false));
      else p.reject(new Error(value));
    },
    names: (list) => { names.clear(); list.forEach((n) => names.add(n)); },
    settings: (messages) => { webMessagesEnabled = messages; },
    dispatch: (data) => listeners.forEach((f) => f({data, source: webview})),
    domReady: (fid) => binding(JSON.stringify({t: 'frameDom', fid})),
    evalFrame: (token, code) => {
      let ok = true, value = null, error = '';
      try {
        const r = (0, eval)(code);
        if (r !== undefined) value = r;
      } catch (e) {
        ok = false;
        error = (e && e.name ? e.name + ': ' : '') + String(e);
      }
      if (!ok) {
        binding(JSON.stringify({t: 'frameResult', token, ok: 0, error}));
        return;
      }
      try {
        binding(JSON.stringify({t: 'frameResult', token, ok: 1, value}));
      } catch (e) {
        binding(JSON.stringify({t: 'frameResult', token, ok: 0, error: 'could not serialize result'}));
      }
    },
    dispatchSharedBufferValue: (buffer, additionalJson) => {
      let additionalData = null;
      try { additionalData = additionalJson ? JSON.parse(additionalJson) : null; }
      catch (e) { additionalData = additionalJson; }
      const event = {type: 'sharedbufferreceived', source: webview, additionalData,
                     getBuffer: () => buffer, buffer};
      sharedListeners.forEach((f) => f(event));
    },
    dispatchSharedBuffer: (encoded, additionalJson) => {
      const bin = atob(encoded);
      const bytes = new Uint8Array(bin.length);
      for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
      window.__wv2.dispatchSharedBufferValue(bytes.buffer, additionalJson);
    },
    dispatchSharedBufferFile: (path, size, access, additionalJson, fallbackEncoded) => {
      let buffer = null;
      try {
        const bytes = new Uint8Array(size);
        buffer = bytes.buffer;
        if (!(window.__wv2_nativeSharedMap &&
              window.__wv2_nativeSharedMap(path, size, access, buffer))) buffer = null;
      } catch (e) { buffer = null; }
      if (!buffer) {
        window.__wv2.dispatchSharedBuffer(fallbackEncoded, additionalJson);
        return;
      }
      // the buffers are compared with the shared memory every few milliseconds while they
      // change, less often while they do not, and not at all once all are released
      if (!window.__wv2_sharedSyncTimer) {
        let delay = 2;
        const tick = () => {
          let state = 0;
          try { state = window.__wv2_nativeSharedSync ? window.__wv2_nativeSharedSync() : 0; } catch (e) {}
          if (!(state & 1)) { window.__wv2_sharedSyncTimer = 0; return; }   // no buffers left
          delay = (state & 2) ? 2 : Math.min(delay * 2, 32);
          window.__wv2_sharedSyncTimer = setTimeout(tick, delay);
        };
        window.__wv2_sharedSyncTimer = setTimeout(tick, delay);
      }
      window.__wv2.dispatchSharedBufferValue(buffer, additionalJson);
    },
  }});
  // Web notifications go to the application's NotificationReceived event, or to the
  // desktop's notifications when it does not handle them. Permission stays the browser's.
  (() => {
    const Native = window.Notification;
    const shown = new Map();
    let seq = 0;
    const perm = () => {
      if (Native) return Native.permission;
      return 'default';
    };
    class Notification extends EventTarget {
      #id; #opts;
      constructor(title, options) {
        if (!new.target) throw new TypeError("Failed to construct 'Notification': Please use the 'new' operator.");
        if (arguments.length < 1) throw new TypeError("Failed to construct 'Notification': 1 argument required.");
        super();
        const o = options || {};
        const abs = (u) => { try { return u ? new URL(String(u), location.href).href : ''; } catch (e) { return ''; } };
        this.#id = Date.now().toString(36) + '-' + (++seq) + '-' + Math.random().toString(36).slice(2);
        this.#opts = {
          title: String(title), body: o.body == null ? '' : String(o.body),
          dir: ['ltr', 'rtl'].includes(o.dir) ? o.dir : 'auto', lang: o.lang == null ? '' : String(o.lang),
          tag: o.tag == null ? '' : String(o.tag), icon: abs(o.icon), badge: abs(o.badge), image: abs(o.image),
          renotify: !!o.renotify, requireInteraction: !!o.requireInteraction, silent: o.silent == null ? null : !!o.silent,
          timestamp: o.timestamp == null ? Date.now() : Number(o.timestamp),
          vibrate: Array.isArray(o.vibrate) ? o.vibrate.map(Number) : (o.vibrate != null ? [Number(o.vibrate)] : []),
        };
        if (this.#opts.renotify && !this.#opts.tag)
          throw new TypeError("Failed to construct 'Notification': Notifications which set the renotify flag must specify a non-empty tag.");
        this.data = o.data === undefined ? null : o.data;
        this.actions = Object.freeze([]);
        this.onclick = this.onshow = this.onerror = this.onclose = null;
        const id = this.#id;
        if (perm() !== 'granted') {
          setTimeout(() => this.#fire('error'), 0);
          return;
        }
        shown.set(id, this);
        binding(JSON.stringify(Object.assign({t: 'notify', id, fid: window.__wv2_frame_id || 0}, this.#opts)));
      }
      #fire(type) {
        const e = new Event(type, {cancelable: type === 'click'});
        const h = this['on' + type];
        if (typeof h === 'function') { try { h.call(this, e); } catch (x) { setTimeout(() => { throw x; }); } }
        this.dispatchEvent(e);
        if (type === 'close' || type === 'error') shown.delete(this.#id);
      }
      static __event(id, type) { const n = shown.get(id); if (n) n.#fire(type); }
      get title() { return this.#opts.title; }
      get body() { return this.#opts.body; }
      get dir() { return this.#opts.dir; }
      get lang() { return this.#opts.lang; }
      get tag() { return this.#opts.tag; }
      get icon() { return this.#opts.icon; }
      get badge() { return this.#opts.badge; }
      get image() { return this.#opts.image; }
      get renotify() { return this.#opts.renotify; }
      get requireInteraction() { return this.#opts.requireInteraction; }
      get silent() { return this.#opts.silent; }
      get timestamp() { return this.#opts.timestamp; }
      get vibrate() { return Object.freeze(this.#opts.vibrate.slice()); }
      close() { if (shown.has(this.#id)) binding(JSON.stringify({t: 'notify_close', id: this.#id})); }
      static get permission() { return perm(); }
      static get maxActions() { return 2; }
      static requestPermission(callback) {
        const p = Native ? Native.requestPermission() : Promise.resolve('denied');
        if (typeof callback === 'function') p.then(callback);
        return p;
      }
    }
    Object.defineProperty(window, 'Notification', {value: Notification, writable: true, configurable: true});
    Object.defineProperty(window, '__wv2_notify_event', {value: (id, type) => Notification.__event(id, type)});
  })();
  // which frame a dedicated worker comes from, for DedicatedWorkerCreated
  if (typeof window.Worker === 'function') {
    window.Worker = new Proxy(window.Worker, {construct(target, args, nt) {
      try { binding(JSON.stringify({t: 'worker', url: new URL(String(args[0]), location.href).href, fid: window.__wv2_frame_id || 0})); } catch (e) {}
      return Reflect.construct(target, args, nt);
    }});
  }
  window.chrome = window.chrome || {};
  Object.defineProperty(window.chrome, 'webview', {value: webview, enumerable: true});
})();)JS";
}

static void devtools_call(View* view, const std::string& method, CefRefPtr<CefDictionaryValue> params, int* id_out) {
  int id = view->browser->GetHost()->ExecuteDevToolsMethod(0, method, params);
  if (id_out) *id_out = id;
}

// DevTools call whose result (the "result" object as JSON) goes to done; done(false, ..) on failure
static void devtools_then(View* v, const std::string& method, CefRefPtr<CefDictionaryValue> params,
                          std::function<void(bool, CefRefPtr<CefDictionaryValue>)> done) {
  int id = v->browser ? v->browser->GetHost()->ExecuteDevToolsMethod(0, method, params) : 0;
  if (!id) { done(false, nullptr); return; }
  v->cdp_callbacks[id] = [done](bool ok, const std::string& text) {
    CefRefPtr<CefValue> parsed = ok ? CefParseJSON(text, JSON_PARSER_RFC) : nullptr;
    if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) { done(false, nullptr); return; }
    done(true, parsed->GetDictionary());
  };
}

// The entries of a WebView's history, and which one is shown. CEF's CanGoBack passes over those a page made
// without a click in it.
static std::pair<int, int> history_place(View* v) {
  struct Count : CefNavigationEntryVisitor {
    int current = 0, total = 0;
    bool Visit(CefRefPtr<CefNavigationEntry>, bool is_current, int index, int count) override {
      if (is_current) current = index;
      total = count;
      return true;
    }
    IMPLEMENT_REFCOUNTING(Count);
  };
  CefRefPtr<Count> n = new Count;
  if (v->browser) v->browser->GetHost()->GetNavigationEntries(n, false);
  return {n->current, n->total};
}

// What the history has of the page there is. The entry CEF calls visible can be of a page that has not come yet.
struct PageEntry { int status = 0; std::string title; };
static PageEntry page_entry(View* v) {
  struct Current : CefNavigationEntryVisitor {
    PageEntry page;
    bool Visit(CefRefPtr<CefNavigationEntry> entry, bool is_current, int, int) override {
      if (is_current && entry && entry->IsValid())   // only as long as this runs
        page = {entry->GetHttpStatusCode(), entry->GetTitle().ToString()};
      return true;
    }
    IMPLEMENT_REFCOUNTING(Current);
  };
  CefRefPtr<Current> c = new Current;
  if (v->browser) v->browser->GetHost()->GetNavigationEntries(c, true);
  return c->page;
}

// CanGoBack and CanGoForward, when they may have changed
// navigated: HistoryChanged is due for it, also where one can go back and forward as before
static void history_report(View* v, bool navigated = false) {
  if (!v->created_sent || v->hidden_extension_tab) return;
  auto [current, total] = history_place(v);
  send_msg(make_msg(WV2_HISTORY_CHANGED, v->id, 0, {current > 0 ? "1" : "0", current + 1 < total ? "1" : "0",
                                                    navigated ? "1" : "0"}));
}

// Source, which for NavigateToString is about:blank
static std::string source_address(const std::string& url) {
  return url.rfind("data:text/html;charset=utf-8;base64,", 0) == 0 ? "about:blank" : unmap_file_url(url);
}

// The first page of the application, or its error page, is there: the about:blank the browser started with
// is not one to go back to
static void history_begin(View* v) {
  if (v->history_begun || !v->browser || !v->created_sent) return;
  v->history_begun = true;
  uint32_t id = v->id;
  devtools_then(v, "Page.resetNavigationHistory", nullptr, [id](bool ok, CefRefPtr<CefDictionaryValue>) {
    hlog("history_begun view=%u ok=%d", id, ok);
    auto it = views.find(id);
    if (it != views.end() && it->second) history_report(it->second);
  });
}

// A page called window.close(). As in Chromium that counts for a page without a history, or in a window
// that a page opened, which the loader knows
static void window_close_asked(uint32_t id) {
  auto it = views.find(id);
  if (it == views.end() || !it->second) return;
  send_msg(make_msg(WV2_WINDOW_CLOSE, id, 0, {history_place(it->second).second <= 1 ? "1" : "0"}));
}

// GoBack and GoForward. Chromium's own pass over the entries a page made without a click in it, which
// would leave an application's page instead of going back in it.
static void history_go(View* v, int step) {
  v->history_steps += step;
  if (v->history_asked) return;
  v->history_asked = true;
  uint32_t id = v->id;
  devtools_then(v, "Page.getNavigationHistory", nullptr, [id](bool ok, CefRefPtr<CefDictionaryValue> r) {
    auto it = views.find(id);
    if (it == views.end() || !it->second || !it->second->browser) return;
    View* v = it->second;
    int steps = v->history_steps;
    v->history_steps = 0;
    v->history_asked = false;
    if (!steps) return;    // another navigation came after it
    CefRefPtr<CefListValue> entries = ok && r ? r->GetList("entries") : nullptr;
    if (!entries) {
      if (steps < 0) v->browser->GoBack(); else v->browser->GoForward();
      return;
    }
    int current = r->GetInt("currentIndex"), last = static_cast<int>(entries->GetSize()) - 1;
    int to = std::max(0, std::min(current + steps, last));
    if (to == current || last < 0) return;
    CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
    p->SetInt("entryId", entries->GetDictionary(to)->GetInt("id"));
    v->browser->GetHost()->ExecuteDevToolsMethod(0, "Page.navigateToHistoryEntry", p);
  });
}

using SessionReply = std::function<void(bool, CefRefPtr<CefDictionaryValue>)>;
static void devtools_session_send_now(uint32_t view, const std::string& session, const std::string& method,
                                      CefRefPtr<CefDictionaryValue> params, SessionReply done);

// A DevTools command, in the page's session or one attached to a target (a worker, an iframe);
// its reply is dropped, or in a target's session goes to done. It is sent from a task of its own: these are mostly sent while a
// DevTools message is being delivered, and Chromium refuses commands sent from there.
static void devtools_session_send(View* v, const std::string& session, const std::string& method,
                                  CefRefPtr<CefDictionaryValue> params, SessionReply done = nullptr) {
  CefPostTask(TID_UI, base::BindOnce(&devtools_session_send_now, v->id, session, method, params, done));
}

static void devtools_session_send_now(uint32_t view, const std::string& session, const std::string& method,
                                      CefRefPtr<CefDictionaryValue> params, SessionReply done) {
  auto it = views.find(view);
  if (it == views.end()) return;
  View* v = it->second;
  if (!v->browser) return;
  if (session.empty()) {
    int root_id = v->browser->GetHost()->ExecuteDevToolsMethod(0, method, params);
    if (root_id) v->own_root_ids.insert(root_id);
    return;
  }
  CefRefPtr<CefDictionaryValue> msg = CefDictionaryValue::Create();
  int id = v->next_session_msg++;
  v->own_session_ids.insert(session + "#" + std::to_string(id));
  if (done) v->session_callbacks[session + "#" + std::to_string(id)] = done;
  msg->SetInt("id", id);
  msg->SetString("method", method);
  msg->SetDictionary("params", params ? params->Copy(false) : CefDictionaryValue::Create());
  if (!session.empty()) msg->SetString("sessionId", session);
  CefRefPtr<CefValue> value = CefValue::Create();
  value->SetDictionary(msg);
  std::string json = CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString();
  v->browser->GetHost()->SendDevToolsMessage(json.data(), json.size());
}

static void workers_auto_attach(View* v, const std::string& session);

// Runtime.evaluate in one of View::contexts
static void context_evaluate(View* v, int context, const std::string& js) {
  CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
  p->SetString("expression", js);
  auto it = v->session_contexts.find(context);
  p->SetInt("contextId", it != v->session_contexts.end() ? it->second.second : context);
  if (it != v->session_contexts.end()) devtools_session_send(v, it->second.first, "Runtime.evaluate", p);
  else devtools_call(v, "Runtime.evaluate", p, nullptr);
}

static void run_in_context(uint32_t view_id, int context, std::string js) {
  auto it = views.find(view_id);
  if (it != views.end() && it->second->contexts.count(context)) context_evaluate(it->second, context, js);
}

static void frame_sessions_send(View* v, const std::string& method, CefRefPtr<CefDictionaryValue> params) {
  for (const auto& kv : v->frame_sessions) devtools_session_send(v, kv.first, method, params);
}

static void session_remove_script(View* v, const std::string& session, const std::string& id) {
  if (id.empty()) return;
  CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
  p->SetString("identifier", id);
  devtools_session_send(v, session, "Page.removeScriptToEvaluateOnNewDocument", p);
}

static void session_add_script(View* v, const std::string& session, const View::DocumentScript& script) {
  CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
  p->SetString("source", script.source);
  if (!script.world.empty()) {
    p->SetString("worldName", script.world);
    CefRefPtr<CefDictionaryValue> b = CefDictionaryValue::Create();
    b->SetString("name", "__wv2_binding");
    b->SetString("executionContextName", script.world);
    devtools_session_send(v, session, "Runtime.addBinding", b);
  }
  devtools_session_send(v, session, "Page.addScriptToEvaluateOnNewDocument", p,
      [view = v->id, session, message = script.message](bool ok, CefRefPtr<CefDictionaryValue> r) {
        auto it = views.find(view);
        if (it == views.end() || !ok || !r) return;
        View* v = it->second;
        auto s = v->frame_sessions.find(session);
        if (s == v->frame_sessions.end()) return;
        std::string id = r->GetString("identifier").ToString();
        for (const auto& d : v->document_scripts)
          if (d.message == message) { s->second.scripts[message] = id; return; }
        session_remove_script(v, session, id);   // removed meanwhile
      });
}

// Page.addScriptToEvaluateOnNewDocument for the page and all its iframes; returns the message id
static int document_script_add(View* v, const std::string& source, const std::string& world) {
  CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
  p->SetString("source", source);
  if (!world.empty()) p->SetString("worldName", world);
  int id = 0;
  devtools_call(v, "Page.addScriptToEvaluateOnNewDocument", p, &id);
  if (!id) return 0;
  v->document_scripts.push_back({id, "", source, world});
  for (const auto& kv : v->frame_sessions) session_add_script(v, kv.first, v->document_scripts.back());
  return id;
}

// the page's session answered: the script's id there, which is the one the application knows
static void document_script_added(View* v, int message, const std::string& id) {
  for (auto it = v->document_scripts.begin(); it != v->document_scripts.end(); ++it) {
    if (it->message != message) continue;
    if (id.empty()) v->document_scripts.erase(it);
    else it->id = id;
    return;
  }
}

static void document_script_remove(View* v, const std::string& id) {
  CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
  p->SetString("identifier", id);
  devtools_call(v, "Page.removeScriptToEvaluateOnNewDocument", p, nullptr);
  for (auto it = v->document_scripts.begin(); it != v->document_scripts.end(); ++it) {
    if (id.empty() || it->id != id) continue;
    for (auto& kv : v->frame_sessions) {
      auto known = kv.second.scripts.find(it->message);
      if (known == kv.second.scripts.end()) continue;   // its answer is on the way
      session_remove_script(v, kv.first, known->second);
      kv.second.scripts.erase(known);
    }
    v->document_scripts.erase(it);
    return;
  }
}

static std::string bootstrap_script(const View* view);

static void session_add_bootstrap(View* v, const std::string& session) {
  auto s = v->frame_sessions.find(session);
  if (s == v->frame_sessions.end()) return;
  session_remove_script(v, session, s->second.bootstrap);
  s->second.bootstrap.clear();
  CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
  p->SetString("source", bootstrap_script(v));
  devtools_session_send(v, session, "Page.addScriptToEvaluateOnNewDocument", p,
      [view = v->id, session](bool ok, CefRefPtr<CefDictionaryValue> r) {
        auto it = views.find(view);
        if (it == views.end() || !ok || !r) return;
        auto s = it->second->frame_sessions.find(session);
        if (s == it->second->frame_sessions.end()) return;
        session_remove_script(it->second, session, s->second.bootstrap);   // two were on the way
        s->second.bootstrap = r->GetString("identifier").ToString();
      });
}

static void session_context_gone(View* v, View::FrameSession& s, int context) {
  auto c = s.contexts.find(context);
  if (c == s.contexts.end()) return;
  v->contexts.erase(c->second);
  v->session_contexts.erase(c->second);
  s.contexts.erase(c);
}

// An iframe got a process of its own; it waits until it is told to run. FALSE for a further
// session of it, which the application attached.
static bool app_wants_target(View* v, const std::string& session, const std::string& type);

static bool frame_attached(View* v, const std::string& parent, CefRefPtr<CefDictionaryValue> params,
                           const std::string& target) {
  std::string session = params->GetString("sessionId").ToString();
  if (session.empty()) return false;
  for (const auto& kv : v->frame_sessions) if (kv.second.target == target) return false;
  View::FrameSession& s = v->frame_sessions[session];
  s.target = target;
  s.parent = parent;
  s.app = app_wants_target(v, parent, "iframe");
  CefRefPtr<CefValue> event = CefValue::Create();
  event->SetDictionary(params->Copy(false));
  s.attached = CefWriteJSON(event, JSON_WRITER_DEFAULT).ToString();
  bool wait = s.app && v->app_attach[parent].waits;
  hlog("frame_session view=%u session=%s", v->id, session.c_str());
  CefRefPtr<CefDictionaryValue> b = CefDictionaryValue::Create();
  b->SetString("name", "__wv2_binding");
  devtools_session_send(v, session, "Page.enable", nullptr);
  devtools_session_send(v, session, "Runtime.addBinding", b);
  devtools_session_send(v, session, "Runtime.enable", nullptr);
  if (v->user_agent_params) devtools_session_send(v, session, "Network.setUserAgentOverride", v->user_agent_params);
  if (v->media_params) devtools_session_send(v, session, "Emulation.setEmulatedMedia", v->media_params);
  if (!v->script_applied) {
    CefRefPtr<CefDictionaryValue> off = CefDictionaryValue::Create();
    off->SetBool("value", true);
    devtools_session_send(v, session, "Emulation.setScriptExecutionDisabled", off);
  }
  session_add_bootstrap(v, session);
  for (const auto& script : v->document_scripts) session_add_script(v, session, script);
  workers_auto_attach(v, session);
  if (!wait) devtools_session_send(v, session, "Runtime.runIfWaitingForDebugger", nullptr);
  return true;
}

static void worker_detached(View* v, const std::string& session);
static void runtime_event(View* v, const std::string& method, CefRefPtr<CefDictionaryValue> params);

// Sessions attached in this one end with it, without an event each
static void session_children_detached(View* v, const std::string& session);

static void frame_detached(View* v, const std::string& session) {
  session_children_detached(v, session);
  auto it = v->frame_sessions.find(session);
  if (it == v->frame_sessions.end()) return;
  for (const auto& c : it->second.contexts) {
    v->contexts.erase(c.second);
    v->session_contexts.erase(c.second);
  }
  v->frame_sessions.erase(it);
  v->app_attach.erase(session);
  const std::string prefix = session + "#";
  for (auto c = v->session_callbacks.lower_bound(prefix); c != v->session_callbacks.end() && c->first.rfind(prefix, 0) == 0;)
    c = v->session_callbacks.erase(c);
  for (auto c = v->own_session_ids.lower_bound(prefix); c != v->own_session_ids.end() && c->rfind(prefix, 0) == 0;)
    c = v->own_session_ids.erase(c);
  runtime_event(v, "frames settled", CefDictionaryValue::Create());   // a crashed iframe may be gone now
}

static void session_children_detached(View* v, const std::string& session) {
  std::vector<std::string> frames, workers;
  for (const auto& kv : v->frame_sessions) if (kv.second.parent == session) frames.push_back(kv.first);
  for (const auto& kv : v->worker_parents) if (kv.second == session) workers.push_back(kv.first);
  for (const auto& child : frames) frame_detached(v, child);
  for (const auto& child : workers) worker_detached(v, child);
}

// The script contexts and binding calls of an iframe's session go the way of the page's
static void frame_session_event(View* v, const std::string& session, const std::string& method,
                                CefRefPtr<CefDictionaryValue> params) {
  if (!params) return;
  if (method == "Page.frameAttached" || method == "Page.frameStartedNavigating") {
    runtime_event(v, method, params);
    return;
  }
  if (method.rfind("Runtime.", 0) != 0) return;
  View::FrameSession& s = v->frame_sessions[session];
  CefRefPtr<CefDictionaryValue> p = params->Copy(false);
  if (method == "Runtime.executionContextCreated") {
    CefRefPtr<CefDictionaryValue> context = p->GetDictionary("context");
    if (!context) return;
    int id = context->GetInt("id"), number = v->next_session_context--;
    session_context_gone(v, s, id);
    s.contexts[id] = number;
    v->session_contexts[number] = {session, id};
    context->SetInt("id", number);
  } else if (method == "Runtime.executionContextDestroyed") {
    session_context_gone(v, s, p->GetInt("executionContextId"));
    return;
  } else if (method == "Runtime.executionContextsCleared") {
    while (!s.contexts.empty()) session_context_gone(v, s, s.contexts.begin()->first);
    return;
  } else if (method == "Runtime.bindingCalled") {
    auto c = s.contexts.find(p->GetInt("executionContextId"));
    if (c == s.contexts.end()) return;
    p->SetInt("executionContextId", c->second);
  } else {
    return;
  }
  runtime_event(v, method, p);
}

static void sw_list_flush(View* v) {
  for (uint32_t req : v->sw_list_requests) send_msg(make_msg(WV2_SW_LIST_RESULT, v->id, req));
  v->sw_list_requests.clear();
}

static void sw_send_worker(View* v, const std::string& target, const View::ProfileWorker& w) {
  auto ver = v->sw_versions.find(target);
  send_msg(make_msg(WV2_SW_WORKER, v->id, 0,
                    {std::to_string(w.id), w.url, ver != v->sw_versions.end() ? ver->second.first : "",
                     ver != v->sw_versions.end() ? ver->second.second : ""}));
}

// a service or shared worker target appeared (discovery) or was attached
static View::ProfileWorker* profile_worker_seen(View* v, const std::string& target, const std::string& type,
                                                const std::string& url) {
  bool sw = type == "service_worker";
  if ((!sw || !(v->profile_watch & 1)) && (type != "shared_worker" || !(v->profile_watch & 2))) return nullptr;
  auto it = v->profile_workers.find(target);
  if (it != v->profile_workers.end()) return &it->second;
  View::ProfileWorker& w = v->profile_workers[target];
  w.type = type;
  w.url = url;
  w.id = v->next_worker_id++;
  if (sw) sw_send_worker(v, target, w);
  else send_msg(make_msg(WV2_SHARED_WORKER, v->id, 0, {std::to_string(w.id), url}));
  return &w;
}

static void profile_worker_gone(View* v, const std::string& target) {
  auto it = v->profile_workers.find(target);
  if (it == v->profile_workers.end()) return;
  uint32_t id = it->second.id;
  if (!it->second.session.empty()) {
    v->worker_sessions.erase(it->second.session);
    v->workers.erase(id);
  }
  v->profile_workers.erase(it);
  send_msg(make_msg(WV2_WORKER_DESTROYED, v->id, 0, {std::to_string(id)}));
}

// ServiceWorker.workerRegistrationUpdated and workerVersionUpdated
static void sw_event(View* v, const std::string& method, CefRefPtr<CefDictionaryValue> params) {
  hlog("sw_event view=%u %s", v->id, method.c_str());
  if (method == "ServiceWorker.workerRegistrationUpdated") {
    CefRefPtr<CefListValue> regs = params->GetList("registrations");
    for (size_t i = 0; regs && i < regs->GetSize(); i++) {
      CefRefPtr<CefDictionaryValue> r = regs->GetDictionary(i);
      if (!r) continue;
      send_msg(make_msg(WV2_SW_REGISTRATION, v->id, 0,
                        {r->GetString("registrationId").ToString(), r->GetString("scopeURL").ToString(),
                         r->GetBool("isDeleted") ? "1" : "0"}));
    }
  } else if (method == "ServiceWorker.workerVersionUpdated") {
    CefRefPtr<CefListValue> versions = params->GetList("versions");
    for (size_t i = 0; versions && i < versions->GetSize(); i++) {
      CefRefPtr<CefDictionaryValue> ver = versions->GetDictionary(i);
      if (!ver) continue;
      std::string reg = ver->GetString("registrationId").ToString(), id = ver->GetString("versionId").ToString();
      std::string target = ver->GetString("targetId").ToString();
      uint32_t worker = 0;
      if (!target.empty()) {
        v->sw_versions[target] = {reg, id};
        auto w = v->profile_workers.find(target);
        if (w != v->profile_workers.end()) worker = w->second.id;
      }
      send_msg(make_msg(WV2_SW_VERSION, v->id, 0,
                        {reg, id, ver->GetString("scriptURL").ToString(), ver->GetString("status").ToString(),
                         ver->GetString("runningStatus").ToString(), std::to_string(worker)}));
    }
  }
}

// Target discovery and the ServiceWorker domain, as the profile's watch asks
static void profile_watch_start(View* v, uint32_t flags) {
  uint32_t added = flags & ~v->profile_watch;
  hlog("profile_watch view=%u flags=%u added=%u", v->id, flags, added);
  v->profile_watch |= flags;
  if (added & 3) {
    CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
    p->SetBool("discover", true);
    devtools_session_send(v, "", "Target.setDiscoverTargets", p);
  }
  if (added & 1) workers_auto_attach(v, "");
  if ((added & 1) && !v->sw_enabled) {
    // on already, for worker_origins: those there are are told only when it is turned on
    int off = v->browser ? v->browser->GetHost()->ExecuteDevToolsMethod(0, "ServiceWorker.disable", nullptr) : 0;
    if (off) v->own_root_ids.insert(off);
    devtools_then(v, "ServiceWorker.enable", CefDictionaryValue::Create(),
                  [view = v->id](bool, CefRefPtr<CefDictionaryValue>) {
                    auto it = views.find(view);
                    if (it == views.end()) return;
                    hlog("sw_enabled view=%u", view);
                    it->second->sw_enabled = true;
                    // the registrations that were there are all sent
                    send_msg(make_msg(WV2_SW_LIST_RESULT, view, 0));
                    sw_list_flush(it->second);
                  });
  }
}

// Whether the application's Target.setAutoAttach asks for a type of target; without a filter
// it asks for all but these two
static bool app_wants_target(View* v, const std::string& session, const std::string& type) {
  auto a = v->app_attach.find(session);
  if (a == v->app_attach.end()) return false;
  CefRefPtr<CefListValue> filter = a->second.filter;
  if (!filter) return type != "browser" && type != "tab";
  for (size_t i = 0; i < filter->GetSize(); i++) {
    CefRefPtr<CefDictionaryValue> e = filter->GetDictionary(i);
    if (e && (!e->HasKey("type") || e->GetString("type").ToString() == type)) return !e->GetBool("exclude");
  }
  return false;
}

// Workers and iframes with a process of their own start paused: attach to these only, in the
// page, in such iframes and in workers
static void workers_auto_attach(View* v, const std::string& session) {
  CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
  p->SetBool("autoAttach", true);
  p->SetBool("waitForDebuggerOnStart", true);
  p->SetBool("flatten", true);
  CefRefPtr<CefListValue> filter = CefListValue::Create();
  size_t n = 0;
  auto include = [&](const char* type) {
    CefRefPtr<CefDictionaryValue> e = CefDictionaryValue::Create();
    e->SetString("type", type);
    e->SetBool("exclude", false);
    filter->SetDictionary(n++, e);
  };
  if (v->workers_attached) include("worker");
  if (!v->worker_sessions.count(session)) include("iframe");
  // a service worker of the page starts paused too, so chrome.webview is there before its script
  if (session.empty() && (v->profile_watch & 1)) include("service_worker");
  // A session has one such setting: what the application asked for goes along
  auto app = v->app_attach.find(session);
  if (app != v->app_attach.end() && app->second.filter) {
    for (size_t i = 0; i < app->second.filter->GetSize(); i++)
      if (CefRefPtr<CefDictionaryValue> e = app->second.filter->GetDictionary(i)) filter->SetDictionary(n++, e->Copy(false));
  }
  bool all = app != v->app_attach.end() && !app->second.filter;
  if (all) {
    for (const char* type : {"browser", "tab"}) {
      include(type);
      filter->GetDictionary(n - 1)->SetBool("exclude", true);
    }
  }
  CefRefPtr<CefDictionaryValue> rest = CefDictionaryValue::Create();
  rest->SetBool("exclude", !all);
  filter->SetDictionary(n, rest);
  p->SetList("filter", filter);
  devtools_session_send(v, session, "Target.setAutoAttach", p);
}

// self.chrome.webview in a worker: postMessage goes out through the __wv2_worker binding
static const char kWorkerBootstrap[] = R"JS((() => {
  if (self.chrome && self.chrome.webview) return;
  const send = self.__wv2_worker;
  if (typeof send !== 'function') return;
  const listeners = new Set();
  const webview = {
    postMessage: (d) => send(JSON.stringify(d === undefined ? null : d)),
    addEventListener: (type, f) => { if (type === 'message' && typeof f === 'function') listeners.add(f); },
    removeEventListener: (type, f) => { if (type === 'message') listeners.delete(f); },
  };
  Object.defineProperty(self, '__wv2_worker_dispatch', {value: (data) => {
    const e = new MessageEvent('message', {data});
    Object.defineProperty(e, 'source', {value: webview});
    listeners.forEach((f) => { try { f(e); } catch (x) { setTimeout(() => { throw x; }); } });
  }});
  self.chrome = self.chrome || {};
  Object.defineProperty(self.chrome, 'webview', {value: webview});
})())JS";

static void worker_attached(View* v, const std::string& parent_session, CefRefPtr<CefDictionaryValue> params) {
  std::string session = params->GetString("sessionId").ToString();
  CefRefPtr<CefDictionaryValue> info = params->GetDictionary("targetInfo");
  if (session.empty() || !info) return;
  if (info->GetString("type").ToString() != "worker") {
    devtools_session_send(v, session, "Runtime.runIfWaitingForDebugger", nullptr);
    return;
  }
  View::Worker w;
  w.session = session;
  w.url = info->GetString("url").ToString();
  auto parent = v->worker_sessions.find(parent_session);
  if (parent != v->worker_sessions.end()) {
    w.parent = parent->second;
    w.frame = v->workers[parent->second].frame;   // the frame the first worker came from
  } else {
    for (auto it = v->worker_intents.begin(); it != v->worker_intents.end(); ++it) {
      if (it->first != w.url) continue;
      w.frame = it->second;
      v->worker_intents.erase(it);
      break;
    }
  }
  uint32_t id = v->next_worker_id++;
  v->workers[id] = w;
  v->worker_sessions[session] = id;
  v->worker_parents[session] = parent_session;
  CefRefPtr<CefDictionaryValue> b = CefDictionaryValue::Create();
  b->SetString("name", "__wv2_worker");
  devtools_session_send(v, session, "Runtime.addBinding", b);
  devtools_session_send(v, session, "Runtime.enable", nullptr);
  CefRefPtr<CefDictionaryValue> e = CefDictionaryValue::Create();
  e->SetString("expression", kWorkerBootstrap);
  devtools_session_send(v, session, "Runtime.evaluate", e);
  workers_auto_attach(v, session);
  hlog("worker_created view=%u id=%u frame=%u parent=%u url=%s", v->id, id, w.frame, w.parent, w.url.c_str());
  std::string frame_url;
  auto fr = v->frame_refs.find(w.frame);
  if (w.frame && fr != v->frame_refs.end() && fr->second) frame_url = fr->second->GetURL().ToString();
  else if (!w.frame && v->browser && v->browser->GetMainFrame()) frame_url = v->browser->GetMainFrame()->GetURL().ToString();
  send_msg(make_msg(WV2_WORKER_CREATED, v->id, 0,
                    {std::to_string(id), w.url, std::to_string(w.frame), std::to_string(w.parent), frame_url}));
  devtools_session_send(v, session, "Runtime.runIfWaitingForDebugger", nullptr);
}

// a service or shared worker session: the first one is kept, for messages
static void profile_worker_attached(View* v, CefRefPtr<CefDictionaryValue> params) {
  std::string session = params->GetString("sessionId").ToString();
  CefRefPtr<CefDictionaryValue> info = params->GetDictionary("targetInfo");
  if (!info) return;
  std::string target = info->GetString("targetId").ToString(), type = info->GetString("type").ToString();
  View::ProfileWorker* w = profile_worker_seen(v, target, type, info->GetString("url").ToString());
  if (!w || !w->session.empty()) {
    devtools_session_send(v, session, "Runtime.runIfWaitingForDebugger", nullptr);
    CefRefPtr<CefDictionaryValue> d = CefDictionaryValue::Create();
    d->SetString("sessionId", session);
    devtools_session_send(v, "", "Target.detachFromTarget", d);
    return;
  }
  w->session = session;
  if (type == "service_worker") {
    View::Worker entry;
    entry.session = session;
    entry.url = w->url;
    v->workers[w->id] = entry;
    v->worker_sessions[session] = w->id;
    if (v->profile_watch & 4) {   // AreWebViewScriptApisEnabledForServiceWorkers
      CefRefPtr<CefDictionaryValue> b = CefDictionaryValue::Create();
      b->SetString("name", "__wv2_worker");
      devtools_session_send(v, session, "Runtime.addBinding", b);
      devtools_session_send(v, session, "Runtime.enable", nullptr);
      CefRefPtr<CefDictionaryValue> e = CefDictionaryValue::Create();
      e->SetString("expression", kWorkerBootstrap);
      devtools_session_send(v, session, "Runtime.evaluate", e);
    }
  }
  devtools_session_send(v, session, "Runtime.runIfWaitingForDebugger", nullptr);
}

// Target discovery: service workers are attached to, for their messages
static void profile_target_event(View* v, const std::string& method, CefRefPtr<CefDictionaryValue> params) {
  if (method == "Target.targetCreated") {
    CefRefPtr<CefDictionaryValue> info = params->GetDictionary("targetInfo");
    if (!info) return;
    std::string target = info->GetString("targetId").ToString(), type = info->GetString("type").ToString();
    View::ProfileWorker* w = profile_worker_seen(v, target, type, info->GetString("url").ToString());
    if (w && type == "service_worker" && w->session.empty()) {
      CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
      p->SetString("targetId", target);
      p->SetBool("flatten", true);
      devtools_session_send(v, "", "Target.attachToTarget", p);
    }
  } else if (method == "Target.targetDestroyed") {
    profile_worker_gone(v, params->GetString("targetId").ToString());
  }
}

static std::string read_text_file(const std::string& path);

// ProcessFailed. The numbers are COREWEBVIEW2_PROCESS_FAILED_KIND and _REASON.
enum { kFailedRenderer = 1, kFailedUnresponsive = 2, kFailedFrameRenderer = 3, kFailedGpu = 6 };
enum { kReasonUnexpected = 0, kReasonUnresponsive = 1, kReasonTerminated = 2, kReasonCrashed = 3,
       kReasonLaunchFailed = 4, kReasonOutOfMemory = 5, kReasonAbnormalExit = 8, kReasonIntegrity = 9 };

// Applications compare exit codes with Windows' exception codes
static int windows_exit_code(int signal) {
  switch (signal) {
    case SIGTRAP: return static_cast<int>(0x80000003);  // breakpoint
    case SIGILL: return static_cast<int>(0xc000001d);   // illegal instruction
    case SIGABRT: return static_cast<int>(0xc0000409);  // fail fast
    case SIGFPE: return static_cast<int>(0xc0000094);   // integer division by zero
    case SIGBUS:
    case SIGSEGV: return static_cast<int>(0xc0000005);  // access violation
    default: return 1;                                  // as from TerminateProcess
  }
}

static void send_process_failed(uint32_t view, int kind, int reason, int code,
                                const std::vector<std::string>& frames = {}) {
  hlog("process_failed view=%u kind=%d reason=%d code=%#x frames=%zu", view, kind, reason, code, frames.size() / 2);
  std::vector<std::string> fields = {std::to_string(kind), std::to_string(reason), std::to_string(code)};
  fields.insert(fields.end(), frames.begin(), frames.end());
  send_msg(make_msg(WV2_CHILD_PROCESS_FAILED, view, 0, fields));
}

// The GPU process, which CEF tells nothing about: a thread waits for its end
static pid_t find_gpu_process() {
  std::map<pid_t, pid_t> parents;
  std::vector<pid_t> found;
  DIR* dir = opendir("/proc");
  if (!dir) return 0;
  while (dirent* e = readdir(dir)) {
    pid_t pid = atoi(e->d_name);
    if (pid <= 0) continue;
    std::string stat = read_text_file("/proc/" + std::string(e->d_name) + "/stat");
    size_t end = stat.rfind(')');
    int parent = 0;
    char state = 0;
    if (end == std::string::npos || sscanf(stat.c_str() + end + 1, " %c %d", &state, &parent) != 2) continue;
    parents[pid] = parent;
    if (state == 'Z' || state == 'X') continue;
    std::string line = read_text_file("/proc/" + std::string(e->d_name) + "/cmdline");
    if (line.find("--type=gpu-process") != std::string::npos) found.push_back(pid);
  }
  closedir(dir);
  for (pid_t pid : found)
    for (pid_t p = pid; p > 1; p = parents.count(p) ? parents[p] : 0)
      if (p == getpid()) return pid;
  return 0;
}

static void gpu_process_failed(int reason, int code) {
  CEF_REQUIRE_UI_THREAD();
  std::lock_guard<std::recursive_mutex> state(state_lock);
  if (ipc_closed) return;
  for (const auto& v : views)
    if (v.second && (v.second->event_flags & 8192)) send_process_failed(v.first, kFailedGpu, reason, code);
}

static void watch_gpu_process() {
  struct {   // struct pidfd_info, which older kernel headers lack
    uint64_t mask, cgroup;
    uint32_t ids[11];
    int32_t exit_code;
  } info;
  static_assert(sizeof(info) == 64, "struct pidfd_info");
  const unsigned long get_info = _IOWR(0xff, 11, info);
  for (;;) {
    pid_t pid = find_gpu_process();
    int fd = pid ? static_cast<int>(syscall(SYS_pidfd_open, pid, 0)) : -1;
    if (fd < 0) {
      std::this_thread::sleep_for(std::chrono::seconds(2));
      continue;
    }
    pollfd p = {fd, POLLIN, 0};
    while (poll(&p, 1, -1) < 0 && errno == EINTR) {}
    // how it ended, from Linux 6.15 on, once its parent has collected it
    bool known = false;
    for (int i = 0; i < 20 && !known; i++) {
      memset(&info, 0, sizeof(info));
      info.mask = 8;   // PIDFD_INFO_EXIT
      known = ioctl(fd, get_info, &info) == 0 && (info.mask & 8);
      if (!known) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    close(fd);
    int reason = kReasonUnexpected, code = 0;
    if (known && WIFSIGNALED(info.exit_code)) {
      int sig = WTERMSIG(info.exit_code);
      reason = sig == SIGKILL || sig == SIGTERM ? kReasonTerminated : kReasonCrashed;
      code = windows_exit_code(sig);
    } else if (known) {
      code = WEXITSTATUS(info.exit_code);
      reason = kReasonAbnormalExit;
    }
    hlog("gpu_process_gone pid=%d known=%d status=%#x", pid, known, known ? info.exit_code : 0);
    CefPostTask(TID_UI, base::BindOnce(&gpu_process_failed, reason, code));
  }
}

static void crashed_frames_report(uint32_t view) {
  std::lock_guard<std::recursive_mutex> state(state_lock);
  auto it = views.find(view);
  if (it == views.end() || !it->second) return;
  std::vector<std::string> frames;
  frames.swap(it->second->crashed_frames);
  if (!frames.empty())
    send_process_failed(view, kFailedFrameRenderer, it->second->crashed_reason, it->second->crashed_code, frames);
}

// The iframes with processes of their own are DevTools targets. When a process crashes each of
// its targets is reported, right after CEF has dropped the frame, which has the name.
static void iframe_target_event(View* v, const std::string& text) {
  CefRefPtr<CefValue> parsed = CefParseJSON(text, JSON_PARSER_RFC);
  CefRefPtr<CefDictionaryValue> d = parsed && parsed->GetType() == VTYPE_DICTIONARY ? parsed->GetDictionary() : nullptr;
  CefRefPtr<CefDictionaryValue> params = d ? d->GetDictionary("params") : nullptr;
  if (!params) return;
  std::string method = d->GetString("method").ToString(), target = params->GetString("targetId").ToString();
  if (CefRefPtr<CefDictionaryValue> info = params->GetDictionary("targetInfo")) {
    if (info->GetString("type").ToString() != "iframe") return;
    View::IframeTarget& t = v->iframe_targets[info->GetString("targetId").ToString()];
    if (!info->GetString("url").empty()) t.url = info->GetString("url").ToString();
    t.parent = info->GetString("parentId").ToString();
  } else if (method == "Target.targetDestroyed") {
    v->iframe_targets.erase(target);
  } else if (method == "Target.targetCrashed" && v->iframe_targets.count(target)) {
    // every WebView is told of every target
    std::string top = target;
    for (int depth = 0; depth < 100 && v->iframe_targets.count(top); depth++) top = v->iframe_targets[top].parent;
    if (top != v->own_target) return;
    std::string url = v->iframe_targets[target].url, name, status = params->GetString("status").ToString();
    for (auto f = v->gone_frames.begin(); f != v->gone_frames.end(); ++f)
      if (f->url == url) {
        name = f->name;
        v->gone_frames.erase(f);
        break;
      }
    // no exit code comes with it
    v->crashed_code = 0;
    v->crashed_reason = status == "killed" ? kReasonTerminated : status == "abnormal" ? kReasonAbnormalExit
                      : status == "failed" ? kReasonLaunchFailed
                      : status.find("oom") != std::string::npos || status.find("memory") != std::string::npos
                          ? kReasonOutOfMemory : kReasonCrashed;
    if (v->crashed_frames.empty()) CefPostTask(TID_UI, base::BindOnce(&crashed_frames_report, v->id));
    v->crashed_frames.push_back(name);
    v->crashed_frames.push_back(url);
  }
}

static void failures_watch_start(View* v) {
  static bool gpu_watched = false;
  if (!gpu_watched) {
    gpu_watched = true;
    std::thread(watch_gpu_process).detach();
  }
  if (v->failures_watched) return;
  devtools_then(v, "Target.getTargetInfo", CefDictionaryValue::Create(),
                [view = v->id](bool ok, CefRefPtr<CefDictionaryValue> r) {
                  auto it = views.find(view);
                  CefRefPtr<CefDictionaryValue> info = ok && r ? r->GetDictionary("targetInfo") : nullptr;
                  if (info && it != views.end()) it->second->own_target = info->GetString("targetId").ToString();
                });
  CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
  if ((v->profile_watch & 3) || v->app_discovers) {   // on already: again, for the targets there are
    p->SetBool("discover", false);
    devtools_session_send(v, "", "Target.setDiscoverTargets", p);
    p = CefDictionaryValue::Create();
  }
  v->failures_watched = true;
  p->SetBool("discover", true);
  devtools_session_send(v, "", "Target.setDiscoverTargets", p);
}

static void worker_detached(View* v, const std::string& session) {
  if (v->worker_parents.erase(session)) session_children_detached(v, session);
  auto s = v->worker_sessions.find(session);
  if (s == v->worker_sessions.end()) return;
  uint32_t id = s->second;
  v->worker_sessions.erase(s);
  v->workers.erase(id);
  send_msg(make_msg(WV2_WORKER_DESTROYED, v->id, 0, {std::to_string(id)}));
}

// DevTools messages that carry a session (workers, and sessions the application attached
// for CallDevToolsProtocolMethodForSession), and replies to devtools_session_send: TRUE
// when handled here, FALSE to let CEF pass it on as an event or a method result
// FALSE for an event of the page's session, which CEF passes on
static bool app_session_event(View* v, const std::string& session, const std::string& method,
                              CefRefPtr<CefDictionaryValue> params) {
  if (session.empty()) return false;
  CefRefPtr<CefValue> value = CefValue::Create();
  value->SetDictionary(params->Copy(false));
  send_msg(make_msg(WV2_CDP_EVENT, v->id, 0, {method, CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString(), session}));
  return true;
}

// The application's commands that would undo what this host set in a session it shares with it.
// TRUE when done here.
static bool app_shared_command(View* v, const std::string& session, const std::string& method,
                               CefRefPtr<CefDictionaryValue> params) {
  if (!session.empty() && !v->frame_sessions.count(session)) return false;
  if (method == "Page.disable" || method == "Runtime.disable") return true;
  if (method == "Runtime.removeBinding" && params->GetString("name").ToString() == "__wv2_binding") return true;
  if (method == "Target.detachFromTarget") {
    auto s = v->frame_sessions.find(params->GetString("sessionId").ToString());
    if (s == v->frame_sessions.end()) return false;
    s->second.app = false;
    return true;
  }
  if (method != "Target.setAutoAttach") return false;
  if (params->GetBool("autoAttach"))
    v->app_attach[session] = {params->GetBool("waitForDebuggerOnStart"),
                              params->GetType("filter") == VTYPE_LIST ? params->GetList("filter")->Copy() : nullptr};
  else
    v->app_attach.erase(session);
  workers_auto_attach(v, session);
  // those attached for us already
  bool wanted = app_wants_target(v, session, "iframe");
  for (auto& kv : v->frame_sessions) {
    if (kv.second.parent != session || kv.second.app == wanted) continue;
    kv.second.app = wanted;
    CefRefPtr<CefDictionaryValue> gone = CefDictionaryValue::Create();
    gone->SetString("sessionId", kv.first);
    gone->SetString("targetId", kv.second.target);
    CefRefPtr<CefValue> event = CefValue::Create();
    event->SetDictionary(gone);
    send_msg(make_msg(WV2_CDP_EVENT, v->id, 0,
                      {wanted ? "Target.attachedToTarget" : "Target.detachedFromTarget",
                       wanted ? kv.second.attached : CefWriteJSON(event, JSON_WRITER_DEFAULT).ToString(), session}));
    // it may still wait for the application
    if (!wanted) devtools_session_send(v, kv.first, "Runtime.runIfWaitingForDebugger", nullptr);
  }
  return true;
}

static bool workers_devtools_message(View* v, const std::string& text) {
  bool has_session = text.find("\"sessionId\"") != std::string::npos;
  // an event, not a message with such a text in it
  bool target_report = !has_session && text.rfind("{\"method\":\"Target.target", 0) == 0;
  if (target_report && v->failures_watched) iframe_target_event(v, text);
  if (v->profile_watch && !has_session &&
      (text.find("\"Target.target") != std::string::npos || text.find("\"ServiceWorker.") != std::string::npos)) {
    CefRefPtr<CefValue> parsed = CefParseJSON(text, JSON_PARSER_RFC);
    CefRefPtr<CefDictionaryValue> d = parsed && parsed->GetType() == VTYPE_DICTIONARY ? parsed->GetDictionary() : nullptr;
    CefRefPtr<CefDictionaryValue> params = d ? d->GetDictionary("params") : nullptr;
    if (params) {
      std::string method = d->GetString("method").ToString();
      if (method.rfind("ServiceWorker.", 0) == 0) sw_event(v, method, params);
      else profile_target_event(v, method, params);
    }
    return false;   // the application may follow these events too
  }
  if (target_report && v->failures_watched && !v->app_discovers) return true;   // only asked for here
  if (!has_session && text.find("Target.attachedToTarget") == std::string::npos &&
      text.find("Target.detachedFromTarget") == std::string::npos) {
    if (text.compare(0, 6, "{\"id\":") != 0) return false;
    return v->own_root_ids.erase(atoi(text.c_str() + 6)) != 0;   // our own command's reply
  }
  CefRefPtr<CefValue> parsed = CefParseJSON(text, JSON_PARSER_RFC);
  if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) return false;
  CefRefPtr<CefDictionaryValue> d = parsed->GetDictionary();
  std::string session = d->GetString("sessionId").ToString();
  if (d->HasKey("id")) {
    int id = d->GetInt("id");
    if (session.empty()) return v->own_root_ids.erase(id) != 0;
    const std::string key = session + "#" + std::to_string(id);
    if (v->own_session_ids.erase(key)) {
      auto cb = v->session_callbacks.find(key);
      if (cb != v->session_callbacks.end()) {
        auto done = cb->second;
        v->session_callbacks.erase(cb);
        done(!d->HasKey("error"), d->GetDictionary("result"));
      }
      return true;
    }
    auto req = v->session_cdp_requests.find(id);
    if (req != v->session_cdp_requests.end()) {
      bool ok = !d->HasKey("error");
      CefRefPtr<CefValue> body = d->GetValue(ok ? "result" : "error");
      std::string json = body ? CefWriteJSON(body, JSON_WRITER_DEFAULT).ToString() : "{}";
      send_msg(make_msg(WV2_CDP_RESULT, v->id, req->second, {ok ? "1" : "0", json}));
      v->session_cdp_requests.erase(req);
      return true;
    }
    return v->worker_sessions.count(session) != 0 || v->frame_sessions.count(session) != 0;
  }
  std::string method = d->GetString("method").ToString();
  CefRefPtr<CefDictionaryValue> params = d->GetDictionary("params");
  bool worker_session = v->worker_sessions.count(session) != 0;
  bool frame_session = v->frame_sessions.count(session) != 0;
  if (params && method == "Target.attachedToTarget" && (session.empty() || worker_session || frame_session)) {
    CefRefPtr<CefDictionaryValue> info = params->GetDictionary("targetInfo");
    std::string type = info ? info->GetString("type").ToString() : "";
    if (type == "iframe" && frame_attached(v, session, params, info->GetString("targetId").ToString())) {
      if (!v->frame_sessions[params->GetString("sessionId").ToString()].app) return true;
      return app_session_event(v, session, method, params);
    }
    if (type == "worker" && v->workers_attached) {
      worker_attached(v, session, params);
      return true;
    }
    if ((type == "service_worker" || type == "shared_worker") && v->profile_watch) {
      profile_worker_attached(v, params);
      return true;
    }
    // the application's: it asked for them to run
    auto app = v->app_attach.find(session);
    if (app != v->app_attach.end() && !app->second.waits && params->GetBool("waitingForDebugger"))
      devtools_session_send(v, params->GetString("sessionId").ToString(), "Runtime.runIfWaitingForDebugger", nullptr);
  }
  if (params && method == "Target.detachedFromTarget" &&
      v->worker_sessions.count(params->GetString("sessionId").ToString())) {
    worker_detached(v, params->GetString("sessionId").ToString());
    return true;
  }
  if (params && method == "Target.detachedFromTarget" &&
      v->frame_sessions.count(params->GetString("sessionId").ToString())) {
    std::string gone = params->GetString("sessionId").ToString();
    bool told = v->frame_sessions[gone].app;
    frame_detached(v, gone);
    return !told || app_session_event(v, session, method, params);
  }
  if (worker_session) {
    if (params && method == "Runtime.bindingCalled" && params->GetString("name").ToString() == "__wv2_worker")
      send_msg(make_msg(WV2_WORKER_MESSAGE, v->id, 0,
                        {std::to_string(v->worker_sessions[session]), params->GetString("payload").ToString()}));
    return true;
  }
  if (frame_session) {
    frame_session_event(v, session, method, params);
    auto s = v->frame_sessions.find(session);
    if (s == v->frame_sessions.end() || !s->second.app ||
        (method == "Runtime.bindingCalled" && params && params->GetString("name").ToString() == "__wv2_binding"))
      return true;
  }
  if (session.empty()) return false;
  // an application session's event
  CefRefPtr<CefValue> pv = d->GetValue("params");
  send_msg(make_msg(WV2_CDP_EVENT, v->id, 0,
                    {method, pv ? CefWriteJSON(pv, JSON_WRITER_DEFAULT).ToString() : "{}", session}));
  return true;
}

static bool save_file(const std::string& path, const std::string& data) {
  std::string tmp = path + ".wv2-XXXXXX";
  int fd = mkstemp(tmp.data());
  if (fd < 0) return false;
  fchmod(fd, 0644);
  size_t off = 0;
  while (off < data.size()) {
    ssize_t n = write(fd, data.data() + off, data.size() - off);
    if (n <= 0) { close(fd); unlink(tmp.c_str()); return false; }
    off += n;
  }
  if (close(fd) || rename(tmp.c_str(), path.c_str())) { unlink(tmp.c_str()); return false; }
  return true;
}

// Page.getResourceContent result as bytes
static std::string resource_bytes(CefRefPtr<CefDictionaryValue> r) {
  std::string content = r->GetString("content").ToString();
  if (!r->GetBool("base64Encoded")) return content;
  CefRefPtr<CefBinaryValue> bin = CefBase64Decode(content);
  std::string out;
  if (bin && bin->GetSize()) {
    out.resize(bin->GetSize());
    bin->GetData(out.data(), out.size(), 0);
  }
  return out;
}

// The page serialized with every src and href made absolute, so saved copies of its
// resources can replace them
static const char kSerializePage[] = R"JS((() => {
  const doc = document.documentElement.cloneNode(true);
  const live = document.documentElement.querySelectorAll('[src],[href]');
  const copies = doc.querySelectorAll('[src],[href]');
  copies.forEach((el, i) => {
    const orig = live[i];
    if (!orig) return;
    if (el.hasAttribute('src') && orig.src) el.setAttribute('src', orig.src);
    if (el.hasAttribute('href') && orig.href && typeof orig.href === 'string') el.setAttribute('href', orig.href);
  });
  const dt = document.doctype;
  const head = dt ? '<!DOCTYPE ' + dt.name + (dt.publicId ? ' PUBLIC "' + dt.publicId + '"' : '') +
      (dt.systemId ? (dt.publicId ? '' : ' SYSTEM') + ' "' + dt.systemId + '"' : '') + '>\n' : '';
  return head + doc.outerHTML;
})())JS";

struct SaveAsJob {
  View* v = nullptr;
  uint32_t view_id = 0, req = 0;
  std::string path, html, files_dir, files_name, frame_id;
  std::vector<std::string> urls;
  std::set<std::string> used_names;
  size_t next = 0;
};

static void save_as_finish(std::shared_ptr<SaveAsJob> job, bool ok) {
  hlog("save_as view=%u ok=%d path=%s", job->view_id, ok ? 1 : 0, job->path.c_str());
  send_msg(make_msg(WV2_SAVE_AS_RESULT, job->view_id, job->req, {ok ? "1" : "0"}));
}

static std::string save_as_file_name(SaveAsJob* job, const std::string& url) {
  std::string name = url.substr(0, url.find_first_of("?#"));
  size_t slash = name.find_last_of('/');
  if (slash != std::string::npos) name = name.substr(slash + 1);
  std::string clean;
  for (char c : name) clean += (isalnum((unsigned char)c) || c == '.' || c == '-' || c == '_') ? c : '_';
  if (clean.empty() || clean == "." || clean == "..") clean = "resource";
  if (clean.size() > 80) clean = clean.substr(clean.size() - 80);
  std::string candidate = clean;
  size_t dot = clean.find_last_of('.');
  for (int n = 1; job->used_names.count(candidate); n++)
    candidate = (dot == std::string::npos || dot == 0) ? clean + "(" + std::to_string(n) + ")"
                                                       : clean.substr(0, dot) + "(" + std::to_string(n) + ")" + clean.substr(dot);
  job->used_names.insert(candidate);
  return candidate;
}

static void save_as_next_resource(std::shared_ptr<SaveAsJob> job) {
  if (job->next >= job->urls.size()) {
    save_as_finish(job, save_file(job->path, job->html));
    return;
  }
  std::string url = job->urls[job->next++];
  CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
  p->SetString("frameId", job->frame_id);
  p->SetString("url", url);
  devtools_then(job->v, "Page.getResourceContent", p, [job, url](bool ok, CefRefPtr<CefDictionaryValue> r) {
    if (ok && r) {
      if (job->used_names.empty()) mkdir(job->files_dir.c_str(), 0755);
      std::string name = save_as_file_name(job.get(), url);
      if (save_file(job->files_dir + "/" + name, resource_bytes(r))) {
        std::string local = job->files_name + "/" + name;
        for (size_t at = 0; (at = job->html.find(url, at)) != std::string::npos; at += local.size())
          job->html.replace(at, url.size(), local);
      }
    }
    save_as_next_resource(job);
  });
}

// kind: 0 the document as loaded, 1 HTML only, 2 single file (MHTML), 3 complete
static void save_as_start(View* v, uint32_t req, int kind, const std::string& path) {
  auto job = std::make_shared<SaveAsJob>();
  job->v = v;
  job->view_id = v->id;
  job->req = req;
  job->path = path;
  if (kind == 2) {
    CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
    p->SetString("format", "mhtml");
    devtools_then(v, "Page.captureSnapshot", p, [job](bool ok, CefRefPtr<CefDictionaryValue> r) {
      save_as_finish(job, ok && r && save_file(job->path, r->GetString("data").ToString()));
    });
    return;
  }
  if (kind == 1 || kind == 3) {
    CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
    p->SetString("expression", kSerializePage);
    p->SetBool("returnByValue", true);
    devtools_then(v, "Runtime.evaluate", p, [job, kind](bool ok, CefRefPtr<CefDictionaryValue> r) {
      CefRefPtr<CefDictionaryValue> res = ok && r ? r->GetDictionary("result") : nullptr;
      if (!res || res->GetType("value") != VTYPE_STRING) { save_as_finish(job, false); return; }
      job->html = res->GetString("value").ToString();
      if (kind == 1) { save_as_finish(job, save_file(job->path, job->html)); return; }
      // complete: the page's resources go to "<name>_files" next to it
      std::string base = job->path;
      size_t slash = base.find_last_of('/'), dot = base.find_last_of('.');
      if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) base = base.substr(0, dot);
      job->files_dir = base + "_files";
      job->files_name = job->files_dir.substr(job->files_dir.find_last_of('/') + 1);
      devtools_then(job->v, "Page.getResourceTree", CefDictionaryValue::Create(),
                    [job](bool ok, CefRefPtr<CefDictionaryValue> r) {
        CefRefPtr<CefDictionaryValue> tree = ok && r ? r->GetDictionary("frameTree") : nullptr;
        CefRefPtr<CefDictionaryValue> frame = tree ? tree->GetDictionary("frame") : nullptr;
        CefRefPtr<CefListValue> res = tree ? tree->GetList("resources") : nullptr;
        if (frame) job->frame_id = frame->GetString("id").ToString();
        static const std::set<std::string> kinds = {"Image", "Stylesheet", "Script", "Font", "Media"};
        for (size_t i = 0; res && i < res->GetSize(); i++) {
          CefRefPtr<CefDictionaryValue> e = res->GetDictionary(i);
          std::string url = e ? e->GetString("url").ToString() : "";
          if (!e || !kinds.count(e->GetString("type").ToString()) || url.compare(0, 5, "data:") == 0) continue;
          if (job->html.find(url) != std::string::npos) job->urls.push_back(url);
        }
        // longest first, so a URL that prefixes another is not replaced inside it
        std::sort(job->urls.begin(), job->urls.end(), [](const std::string& a, const std::string& b) {
          return a.size() > b.size();
        });
        save_as_next_resource(job);
      });
    });
    return;
  }
  devtools_then(v, "Page.getResourceTree", CefDictionaryValue::Create(), [job](bool ok, CefRefPtr<CefDictionaryValue> r) {
    CefRefPtr<CefDictionaryValue> tree = ok && r ? r->GetDictionary("frameTree") : nullptr;
    CefRefPtr<CefDictionaryValue> frame = tree ? tree->GetDictionary("frame") : nullptr;
    if (!frame) { save_as_finish(job, false); return; }
    CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
    p->SetString("frameId", frame->GetString("id"));
    p->SetString("url", frame->GetString("url"));
    devtools_then(job->v, "Page.getResourceContent", p, [job](bool ok, CefRefPtr<CefDictionaryValue> r) {
      save_as_finish(job, ok && r && save_file(job->path, resource_bytes(r)));
    });
  });
}

// a frame's host object names, for its script
static std::string frame_names_js(const std::vector<std::string>& names) {
  std::string list = "[";
  for (size_t i = 0; i < names.size(); i++) list += (i ? "," : "") + json_quote(names[i]);
  return "window.__wv2 && window.__wv2.names(" + list + "])";
}

static void run_in_page(View* view, const std::string& js) {
  if (view->browser) view->browser->GetMainFrame()->ExecuteJavaScript(js, "", 0);
}

static CefRefPtr<CefFrame> view_frame(View* v, uint32_t frame_id) {
  if (!v || !v->browser) return nullptr;
  if (!frame_id) return v->browser->GetMainFrame();
  auto ref = v->frame_refs.find(frame_id);
  if (ref != v->frame_refs.end() && ref->second) return ref->second;
  auto ident = v->frame_identifiers.find(frame_id);
  if (ident != v->frame_identifiers.end() && !ident->second.empty())
    return v->browser->GetFrameByIdentifier(CefString(ident->second));
  return nullptr;
}

static std::string random_token();

// an iframe's host object names, for a new document of it (script context_id)
static void give_frame_names(View* v, uint32_t frame_id, int context_id) {
  auto it = v->frame_host_objects.find(frame_id);
  if (!frame_id || it == v->frame_host_objects.end() || it->second.empty()) return;
  context_evaluate(v, context_id, frame_names_js(it->second));
}

// Sends each frame a token, which it returns from its own
// script context: that context's frame is then known to be this frame. Sent when a context
// of a frame not yet known appears.
static void send_frame_hellos(uint32_t view_id) {
  auto it = views.find(view_id);
  if (it == views.end() || !it->second || !it->second->browser) return;
  View* v = it->second;
  v->hellos_posted = false;
  if (v->hello_tokens.size() > 1024) v->hello_tokens.clear();
  auto hello = [v](CefRefPtr<CefFrame> frame, uint32_t id, const std::string& key) {
    if (!frame || !frame->IsValid()) return;
    std::string token = random_token();
    v->hello_tokens[token] = {id, key};
    frame->ExecuteJavaScript("window.__wv2_hello && window.__wv2_hello('" + token + "')", "", 0);
  };
  hello(v->browser->GetMainFrame(), 0, "");
  for (const auto& kv : v->frame_objects) hello(kv.second, 0, kv.first);
  for (const auto& f : v->new_frames) hello(f.frame, 0, f.key);
}

// A new page in a known iframe: which of its CefFrames is it in?
static void send_page_hello(uint32_t view_id, std::string ident) {
  auto it = views.find(view_id);
  if (it == views.end() || !it->second) return;
  View* v = it->second;
  auto known = v->devtools_frames.find(ident);
  if (known == v->devtools_frames.end() || !known->second) return;
  std::vector<std::pair<std::string, CefRefPtr<CefFrame>>> frames;
  for (const auto& kv : v->frame_ids)
    if (kv.second == known->second) frames.emplace_back(kv.first, v->frame_objects[kv.first]);
  if (v->hello_tokens.size() > 1024) v->hello_tokens.clear();
  for (auto& f : frames) {
    if (!f.second || !f.second->IsValid()) continue;
    std::string token = random_token();
    v->hello_tokens[token] = {0, f.first};
    f.second->ExecuteJavaScript("window.__wv2_hello && window.__wv2_hello('" + token + "')", "", 0);
  }
}

static void post_frame_hellos(View* v) {
  if (v->hellos_posted) return;
  v->hellos_posted = true;
  CefPostTask(TID_UI, base::BindOnce(&send_frame_hellos, v->id));
}

static void run_in_frame(View* v, uint32_t frame_id, const std::string& js) {
  CefRefPtr<CefFrame> frame = view_frame(v, frame_id);
  if (frame) frame->ExecuteJavaScript(js, "", 0);
}

// A synchronous host object call, from the frame the renderer named
static void sync_call_ui(int fd, int browser_id, std::string frame_ident, std::string object,
                         std::string member, std::string args) {
  for (const auto& kv : views) {
    View* v = kv.second;
    if (!v || !v->browser || v->browser->GetIdentifier() != browser_id) continue;
    CefRefPtr<CefFrame> main = v->browser->GetMainFrame();
    uint32_t frame_id = 0;
    if (!main || main->GetIdentifier().ToString() != frame_ident) {
      auto fit = v->frame_ids.find(frame_ident);
      if (fit == v->frame_ids.end()) break;
      frame_id = fit->second;
    }
    // the caller's address: the iframe may show the next page already
    CefRefPtr<CefFrame> frame = main;
    if (frame_id) {
      auto object = v->frame_objects.find(frame_ident);
      if (object == v->frame_objects.end() || !object->second) break;
      frame = object->second;
    }
    sync_call_send(fd, v->id, frame_id, frame ? unmap_file_url(frame->GetURL().ToString()) : "", object, member, args);
    return;
  }
  sync_reply(fd, make_msg(WV2_HOST_OBJECT_RESULT, 0, 0, {"0", "the WebView is gone"}));
}

// Runs an extension's script in a frame: in the extension's content-script world there, and in
// the main world only when the frame is one of the extension's own pages. An empty ext_id
// means every extension's world.
static void extension_run_in_frame(View* v, uint32_t frame_id, const std::string& ext_id, const std::string& js) {
  CefRefPtr<CefFrame> frame = view_frame(v, frame_id);
  if (!frame) return;
  std::string url = frame->GetURL().ToString();
  for (const char* scheme : {"wv2-extension://", "chrome-extension://"}) {
    size_t n = strlen(scheme);
    if (url.compare(0, n, scheme) != 0) continue;
    std::string page_ext = url.substr(n, url.find('/', n) - n);
    if (ext_id.empty() || page_ext == ext_id) frame->ExecuteJavaScript(js, "", 0);
  }
  std::set<std::string> idents;  // the frame's DevTools ids
  for (const auto& kv : v->devtools_frames)
    if (kv.second == frame_id) idents.insert(kv.first);
  for (const auto& kv : v->contexts) {
    const View::ScriptContext& c = kv.second;
    if (c.is_default || !idents.count(c.frame_ident) || c.name.rfind("wv2-ext-", 0) != 0) continue;
    if (!ext_id.empty() && c.name != "wv2-ext-" + ext_id) continue;
    context_evaluate(v, kv.first, js);
  }
}

static std::string extension_id_of_key(const std::string& key) {
  auto it = extension_runtimes.find(key);
  return it != extension_runtimes.end() ? it->second->id : std::string();
}

static void extension_set_context_frame_id_ui(uint32_t view_id, int context_id, uint32_t frame_id) {
  auto it = views.find(view_id);
  if (it == views.end() || !it->second || !it->second->browser) return;
  context_evaluate(it->second, context_id, "window.__wv2_frame_id = " + std::to_string(frame_id) + ";");
}

static CefRefPtr<CefCookieManager> view_cookie_manager(View* v) {
  if (v && v->request_context) return v->request_context->GetCookieManager(nullptr);
  return CefCookieManager::GetGlobalManager(nullptr);
}

// a token a page cannot guess
static std::string random_token() {
  unsigned char b[16] = {};
  int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd >= 0) {
    if (read(fd, b, sizeof(b)) != (ssize_t)sizeof(b)) memset(b, 0, sizeof(b));
    close(fd);
  }
  static const char hex[] = "0123456789abcdef";
  std::string t;
  for (unsigned char c : b) { t += hex[c >> 4]; t += hex[c & 15]; }
  return t;
}
struct FrameResultTarget { uint32_t view = 0, req = 0, frame = 0; };
static std::map<std::string, FrameResultTarget> pending_frame_results;
struct ExtEvalTarget { bool background = false; std::string runtime_key; uint32_t view = 0, frame = 0, req = 0;
                       uint32_t eval_view = 0, eval_frame = 0; };
static std::map<std::string, ExtEvalTarget> pending_ext_frame_evals;

static void mark_frame(View* v, uint32_t frame_id, CefRefPtr<CefFrame> frame) {
  if (!v || !frame || frame->IsMain()) return;
  std::string id = std::to_string(frame_id);
  std::string set_attr = "try { if (document.documentElement) document.documentElement.setAttribute('data-wv2-frame-id', '" + id + "'); } catch (e) {}";
  frame->ExecuteJavaScript("window.__wv2_frame_id = " + id + ";" + set_attr +
      "if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', function() {" +
      set_attr +
      "try { window.__wv2 && window.__wv2.domReady && window.__wv2.domReady(" + id + "); } catch (e) {} });",
      "", 0);
}

static void execute_frame_script(View* v, uint32_t frame_id, uint32_t req, const std::string& script) {
  CefRefPtr<CefFrame> frame = view_frame(v, frame_id);
  if (!frame) {
    send_msg(make_msg(WV2_SCRIPT_RESULT, v->id, req, {"0", "frame was destroyed"}));
    return;
  }
  std::string token = random_token();
  pending_frame_results[token] = {v->id, req, frame_id};
  std::string js = "window.__wv2 && window.__wv2.evalFrame(" + json_quote(token) + "," + json_quote(script) + ")";
  frame->ExecuteJavaScript(js, "", 0);
}

static void menu_append_u32(std::string& out, uint32_t value) {
  out.append(reinterpret_cast<const char*>(&value), 4);
}

static void serialize_menu_model(CefRefPtr<CefMenuModel> model, std::string& out) {
  std::vector<size_t> visible;
  if (model) {
    size_t count = model->GetCount();
    for (size_t i = 0; i < count; i++)
      if (model->IsVisibleAt(i)) visible.push_back(i);
  }
  menu_append_u32(out, static_cast<uint32_t>(visible.size()));
  for (size_t index : visible) {
    int command_id = model->GetCommandIdAt(index);
    CefMenuModel::MenuItemType type = model->GetTypeAt(index);
    uint32_t kind = 0;
    switch (type) {
      case MENUITEMTYPE_COMMAND: kind = 0; break;
      case MENUITEMTYPE_CHECK: kind = 1; break;
      case MENUITEMTYPE_RADIO: kind = 2; break;
      case MENUITEMTYPE_SEPARATOR: kind = 3; break;
      case MENUITEMTYPE_SUBMENU: kind = 4; break;
      default: kind = 0; break;
    }
    uint32_t flags = (model->IsEnabledAt(index) ? 1u : 0u) | (model->IsCheckedAt(index) ? 2u : 0u);
    std::string label = model->GetLabelAt(index).ToString();
    menu_append_u32(out, static_cast<uint32_t>(static_cast<int32_t>(command_id)));
    menu_append_u32(out, kind);
    menu_append_u32(out, flags);
    menu_append_u32(out, static_cast<uint32_t>(label.size()));
    out += label;
    if (type == MENUITEMTYPE_SUBMENU) serialize_menu_model(model->GetSubMenuAt(index), out);
    else menu_append_u32(out, 0);
  }
}

static bool menu_blob_read_u32(const std::string& blob, size_t& pos, uint32_t& value) {
  if (pos + 4 > blob.size()) return false;
  memcpy(&value, blob.data() + pos, 4);
  pos += 4;
  return true;
}

static bool menu_blob_read_string(const std::string& blob, size_t& pos, std::string& value) {
  uint32_t len = 0;
  if (!menu_blob_read_u32(blob, pos, len) || len > 65536 || pos + len > blob.size()) return false;
  value.assign(blob.data() + pos, len);
  pos += len;
  return true;
}

// The items of an application's that it has not disabled, and the checked ones: CEF says of all
// commands it does not know that they are disabled and not checked (UI thread, those of the menu that is made)
static std::set<int> app_menu_enabled, app_menu_checked;

static bool populate_menu_model(CefRefPtr<CefMenuModel> model, const std::string& blob, size_t& pos) {
  uint32_t count = 0;
  if (!menu_blob_read_u32(blob, pos, count) || count > 4096) return false;
  for (uint32_t i = 0; i < count; i++) {
    uint32_t command_u = 0, kind = 0, flags = 0;
    std::string label;
    if (!menu_blob_read_u32(blob, pos, command_u) ||
        !menu_blob_read_u32(blob, pos, kind) ||
        !menu_blob_read_u32(blob, pos, flags) ||
        !menu_blob_read_string(blob, pos, label)) return false;
    int command_id = static_cast<int>(static_cast<int32_t>(command_u));
    if (command_id > APP_MENU_COMMAND_FIRST && (flags & 1)) app_menu_enabled.insert(command_id);
    if (command_id > APP_MENU_COMMAND_FIRST && (flags & 2)) app_menu_checked.insert(command_id);
    CefRefPtr<CefMenuModel> sub;
    if (model) {
      switch (kind) {
        case 1:
          model->AddCheckItem(command_id, CefString(label));
          if (flags & 2) model->SetChecked(command_id, true);
          if (!(flags & 1)) model->SetEnabled(command_id, false);
          break;
        case 2:
          model->AddRadioItem(command_id, CefString(label), 0);
          if (flags & 2) model->SetChecked(command_id, true);
          if (!(flags & 1)) model->SetEnabled(command_id, false);
          break;
        case 3:
          model->AddSeparator();
          break;
        case 4:
          sub = model->AddSubMenu(command_id, CefString(label));
          if (!(flags & 1)) model->SetEnabled(command_id, false);
          break;
        default:
          model->AddItem(command_id, CefString(label));
          if (!(flags & 1)) model->SetEnabled(command_id, false);
          break;
      }
    }
    // All items carry a nested children blob (normally empty count=0).
    if (!populate_menu_model(kind == 4 ? sub : nullptr, blob, pos)) return false;
  }
  return true;
}

static void rebuild_menu_model(CefRefPtr<CefMenuModel> model, const std::string& blob) {
  if (!model) return;
  model->Clear();
  app_menu_enabled.clear();
  app_menu_checked.clear();
  size_t pos = 0;
  populate_menu_model(model, blob, pos);
}

static bool extension_dispatch_menu_command(View* v, int command_id);
static void extension_add_context_menus(View* v, CefRefPtr<CefFrame> frame,
                                        CefRefPtr<CefContextMenuParams> params,
                                        CefRefPtr<CefMenuModel> model);
static uint32_t extension_frame_id_for(View* v, CefRefPtr<CefFrame> frame);
static std::string context_menu_native_action_for(int command_id, const std::string& label);

// The DevTools window has a client of its own: with the WebView's it would take the place of
// the WebView's browser here
class DevToolsClient : public CefClient {
  IMPLEMENT_REFCOUNTING(DevToolsClient);
};
static void devtools_window_open(CefRefPtr<CefBrowserHost> host, int x, int y) {
  host->ShowDevTools(CefWindowInfo(), new DevToolsClient, CefBrowserSettings(), CefPoint(x, y));
}

static void save_as_chosen(View* v, const std::string& url) {
  v->save_as_urls[url] = std::chrono::steady_clock::now();
}

// The empty files the loader made so that no other download takes the name (UI thread), by view and
// download. Chromium writes to a file of its own beside it until the download is complete.
struct ReservedFile {
  std::string path;
  std::string moved_from;   // the download is broken off: what there is of it was here, and is at path
  dev_t dev = 0;            // and is this file
  ino_t ino = 0;
};
static std::map<std::pair<uint32_t, uint32_t>, ReservedFile> reserved_files;
static std::set<std::pair<uint32_t, uint32_t>> asked_downloads;   // the loader has not answered yet

static void remove_if_empty(const std::string& path) {
  struct stat info;
  if (!lstat(path.c_str(), &info) && S_ISREG(info.st_mode) && !info.st_size) unlink(path.c_str());
}

// Never over another file. Some file systems, such as NFS, only know the second way
static bool rename_to_free_name(const std::string& from, const std::string& to) {
  if (!renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE)) return true;
  if (errno != EINVAL && errno != ENOSYS) return false;
  return !link(from.c_str(), to.c_str()) && !unlink(from.c_str());
}

// What there is of a broken-off download gets the name the application knows; without anything the
// name is free again
static void download_part_show(std::pair<uint32_t, uint32_t> key, const std::string& part) {
  auto it = reserved_files.find(key);
  if (it == reserved_files.end() || !it->second.moved_from.empty()) return;
  struct stat info;
  const std::string& path = it->second.path;
  if (!part.empty() && part != path && !lstat(path.c_str(), &info) && S_ISREG(info.st_mode) && !info.st_size &&
      !lstat(part.c_str(), &info) && S_ISREG(info.st_mode) && !rename(part.c_str(), path.c_str())) {
    it->second.moved_from = part;
    it->second.dev = info.st_dev;
    it->second.ino = info.st_ino;
    return;
  }
  remove_if_empty(path);
  reserved_files.erase(it);
}

// Before it is resumed: Chromium looks for the part where it wrote it, and starts again without it.
// The name stays the download's
static void download_part_return(std::pair<uint32_t, uint32_t> key) {
  auto it = reserved_files.find(key);
  if (it == reserved_files.end()) return;
  if (it->second.moved_from.empty()) return;
  int file = -1;
  if (rename_to_free_name(it->second.path, it->second.moved_from))
    file = open(it->second.path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
  else
    hlog("download_part_lost %s errno=%d", it->second.path.c_str(), errno);
  it->second.moved_from.clear();
  if (file >= 0) close(file);
  else reserved_files.erase(it);
}

// The download gets a new file: the empty one goes, and a part Chromium did not ask for, as it
// starts some downloads again by itself
static void download_file_forget(std::pair<uint32_t, uint32_t> key) {
  auto it = reserved_files.find(key);
  if (it == reserved_files.end()) return;
  const ReservedFile& f = it->second;
  struct stat info;
  if (f.moved_from.empty()) remove_if_empty(f.path);
  else if (!lstat(f.path.c_str(), &info) && info.st_dev == f.dev && info.st_ino == f.ino) unlink(f.path.c_str());
  reserved_files.erase(it);
}

// COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON, and whether Chromium can resume such a download
static int download_reason(cef_download_interrupt_reason_t reason, bool* can_resume) {
  static const struct { int cef, wv2; bool resume; } reasons[] = {
    {1, 1, true}, {2, 2, true}, {3, 3, true}, {5, 4, true}, {6, 5, true}, {7, 6, false}, {10, 7, true},
    {11, 8, false}, {12, 9, false}, {13, 10, true}, {14, 11, true}, {20, 12, true}, {21, 13, true},
    {22, 14, true}, {23, 15, true}, {24, 16, false}, {30, 17, true}, {31, 18, true}, {33, 19, false},
    {34, 20, false}, {35, 21, false}, {36, 22, false}, {37, 23, true}, {38, 24, true}, {39, 25, false},
    {40, 26, false}, {41, 27, true}, {50, 29, true},
  };
  for (const auto& r : reasons)
    if (r.cef == (int)reason) { *can_resume = r.resume; return r.wv2; }
  *can_resume = false;
  return reason == 0 ? 0 : 12;
}

// Whether the user chose "Save as" for a download that starts now. A choice nothing came of is not
// to count for a later download of the address
static bool save_as_take(View* v, const std::string& original_url, const std::string& url) {
  const auto now = std::chrono::steady_clock::now();
  for (auto it = v->save_as_urls.begin(); it != v->save_as_urls.end();)
    it = now - it->second > std::chrono::seconds(60) ? v->save_as_urls.erase(it) : std::next(it);
  return v->save_as_urls.erase(original_url) || v->save_as_urls.erase(url);
}

static void execute_context_menu_command(uint32_t view_id, int command_id) {
  auto it = views.find(view_id);
  if (it == views.end() || !it->second->browser) return;
  View* v = it->second;
  if (extension_dispatch_menu_command(v, command_id)) return;
  if (command_id > APP_MENU_COMMAND_FIRST) {
    send_msg(make_msg(WV2_CONTEXT_MENU_COMMAND, view_id, 0, {std::to_string(command_id)}));
    return;
  }
  CefRefPtr<CefBrowserHost> host = v->browser->GetHost();
  if (command_id == IDC_CONTENT_CONTEXT_SAVELINKAS || command_id == IDC_CONTENT_CONTEXT_SAVEIMAGEAS ||
      command_id == IDC_CONTENT_CONTEXT_SAVEAVAS) {
    const std::string url = command_id == IDC_CONTENT_CONTEXT_SAVELINKAS ? v->menu_link_url : v->menu_source_url;
    const std::string scheme = url.substr(0, url.find(':'));   // Chromium gives it in lower case
    if (scheme != "http" && scheme != "https" && scheme != "data" && scheme != "blob" && scheme != "file") return;
    save_as_chosen(v, url);
    host->StartDownload(url);
    return;
  }
  std::string native_action;
  auto nait = v->context_menu_actions.find(command_id);
  if (nait != v->context_menu_actions.end()) native_action = nait->second;
  if (native_action.empty()) native_action = context_menu_native_action_for(command_id, "");
  if (!native_action.empty()) {
    if (native_action == "back") { v->browser->GoBack(); return; }
    if (native_action == "forward") { v->browser->GoForward(); return; }
    if (native_action == "reload") { v->browser->Reload(); return; }
    if (native_action == "reload_nocache") { v->browser->ReloadIgnoreCache(); return; }
    if (native_action == "stop") { v->browser->StopLoad(); return; }
    if (native_action == "print") { host->Print(); return; }
    if (native_action == "undo") { run_in_frame(v, 0, "document.execCommand('undo')"); return; }
    if (native_action == "redo") { run_in_frame(v, 0, "document.execCommand('redo')"); return; }
    if (native_action == "cut") { run_in_frame(v, 0, "document.execCommand('cut')"); return; }
    if (native_action == "copy") { run_in_frame(v, 0, "document.execCommand('copy')"); return; }
    if (native_action == "paste") { run_in_frame(v, 0, "document.execCommand('paste')"); return; }
    if (native_action == "delete") { run_in_frame(v, 0, "document.execCommand('delete')"); return; }
    if (native_action == "select_all") { run_in_frame(v, 0, "document.execCommand('selectAll')"); return; }
    if (native_action == "find") return;
    if (native_action == "save_as" || native_action == "cast" || native_action == "view_source" ||
        native_action == "spellcheck")
      return;
    if (native_action == "inspect") {
      if (v->devtools_enabled) devtools_window_open(host, v->menu_x, v->menu_y);
      return;
    }
  }
  switch (command_id) {
    case MENU_ID_BACK: v->browser->GoBack(); break;
    case MENU_ID_FORWARD: v->browser->GoForward(); break;
    case MENU_ID_RELOAD: v->browser->Reload(); break;
    case MENU_ID_RELOAD_NOCACHE: v->browser->ReloadIgnoreCache(); break;
    case MENU_ID_STOPLOAD: v->browser->StopLoad(); break;
    case MENU_ID_UNDO: run_in_frame(v, 0, "document.execCommand('undo')"); break;
    case MENU_ID_REDO: run_in_frame(v, 0, "document.execCommand('redo')"); break;
    case MENU_ID_CUT: run_in_frame(v, 0, "document.execCommand('cut')"); break;
    case MENU_ID_COPY: run_in_frame(v, 0, "document.execCommand('copy')"); break;
    case MENU_ID_PASTE:
    case MENU_ID_PASTE_MATCH_STYLE:
      run_in_frame(v, 0, "document.execCommand('paste')");
      break;
    case MENU_ID_DELETE: run_in_frame(v, 0, "document.execCommand('delete')"); break;
    case MENU_ID_SELECT_ALL: run_in_frame(v, 0, "document.execCommand('selectAll')"); break;
    case MENU_ID_PRINT: host->Print(); break;
    default: break;
  }
}

static std::string read_text_file(const std::string& path) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return "";
  std::string data;
  char buf[65536];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) data.append(buf, n);
  fclose(f);
  return data;
}

static std::string extension_match_check(const std::vector<std::string>& patterns) {
  std::string list = "[";
  for (size_t i = 0; i < patterns.size(); i++) {
    if (i) list += ",";
    list += json_quote(patterns[i]);
  }
  list += "]";
  return "var __wv2_ext_patterns = " + list + ";"
    "function __wv2_ext_match(pat) {"
    "  var m = /^(\\*|https?|file|ftp):\\/\\/([^\\/]*)(\\/.*)$/.exec(pat);"
    "  if (!m) return false;"
    "  var scheme = location.protocol.replace(/:$/,'');"
    "  if (m[1] !== '*' && m[1] !== scheme) return false;"
    "  var host = location.hostname;"
    "  if (m[2] !== '*') {"
    "    if (m[2].indexOf('*.') === 0) {"
    "      var base = m[2].slice(2);"
    "      if (!(host === base || host.endsWith('.' + base))) return false;"
    "    } else if (host !== m[2]) return false;"
    "  }"
    "  var re = m[3].split('*').map(function(s){return s.replace(/[.*+?^${}()|[\\]\\\\]/g, '\\\\$&');}).join('.*');"
    "  try { return new RegExp('^' + re + '$').test(location.pathname + location.search); }"
    "  catch (e) { return false; }"
    "}"
    "if (!__wv2_ext_patterns.some(__wv2_ext_match)) return;";
}

static void register_hidden_extension_relay(View* v) {
  if (!v || !v->hidden_extension_tab) return;
  CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
  std::string source =
    "(function(){\n"
    "var binding = window.__wv2_binding;\n"
    "if (!binding) return;\n"
    "delete window.__wv2_binding;\n"
    "Object.defineProperty(window, '__wv2_hello', {value: function(n) {\n"
    "  try { binding(JSON.stringify({t: 'hello', n: String(n)})); } catch (e) {}\n"
    "}});\n" + extension_runtime_js() + "\n"
    "window.__wv2_ext_install(function(payload){\n"
    "  var s; try { s = JSON.stringify(payload); } catch (e) { return; }\n"
    "  try { binding(s); } catch (e) {}\n"
    "});\n"
    "})();";
  p->SetString("source", source);
  int id = 0;
  devtools_call(v, "Page.addScriptToEvaluateOnNewDocument", p, &id);
  if (id) {
    v->extension_script_requests[id] = "";
    v->hidden_pending_scripts++;
  }
}

static void register_extension_script(View* v, const std::string& ext_id, const std::string& wrapper) {
  // the extension's world gets a binding of its own, so its calls come from that world
  CefRefPtr<CefDictionaryValue> b = CefDictionaryValue::Create();
  b->SetString("name", "__wv2_binding");
  b->SetString("executionContextName", "wv2-ext-" + ext_id);
  devtools_call(v, "Runtime.addBinding", b, nullptr);
  int id = document_script_add(v, wrapper, "wv2-ext-" + ext_id);
  if (id) {
    v->extension_script_requests[id] = ext_id;
    if (v->hidden_extension_tab) v->hidden_pending_scripts++;
  }
}

static bool extension_relative_file(const std::string& folder, const std::string& name, std::string* out) {
  if (name.empty() || name[0] == '/' || name.find("..") != std::string::npos) return false;
  std::string data = read_text_file(folder + "/" + name);
  if (data.empty()) return false;
  *out = data;
  return true;
}

static std::string extension_script_safe(std::string source) {
  for (size_t i = 0; i + 8 < source.size();) {
    if (source[i] == '<' && source[i + 1] == '/') {
      bool match = true;
      const char* word = "script";
      for (int k = 0; k < 6; k++) {
        if (tolower((unsigned char)source[i + 2 + k]) != word[k]) { match = false; break; }
      }
      if (match) {
        source.replace(i, 8, "<\\/script");
        i += 9;
        continue;
      }
    }
    i++;
  }
  return source;
}

static size_t extension_find_ci(const std::string& hay, const std::string& needle, size_t start = 0) {
  if (needle.empty()) return start;
  for (size_t i = start; i + needle.size() <= hay.size(); i++) {
    bool ok = true;
    for (size_t j = 0; j < needle.size(); j++) {
      if (tolower((unsigned char)hay[i + j]) != tolower((unsigned char)needle[j])) { ok = false; break; }
    }
    if (ok) return i;
  }
  return std::string::npos;
}

static std::string extension_profile_key(const View* v) {
  return std::string(v->in_private ? "private:" : "persist:") + safe_profile_dir(v->profile_name);
}

static std::string extension_runtime_key(const View* v, const std::string& ext_id) {
  return extension_profile_key(v) + "|" + ext_id;
}

static void action_ui_rebuild_view(uint32_t view_id);
static ExtensionActionTabState* extension_action_tab_state(ExtensionRuntime* rt, uint32_t tab_id,
                                                            bool create) {
  if (!rt || !tab_id) return nullptr;
  auto it = rt->action_tab_states.find(tab_id);
  if (it != rt->action_tab_states.end()) return &it->second;
  if (!create) return nullptr;
  return &rt->action_tab_states[tab_id];
}
static bool extension_action_tab_valid(ExtensionRuntime* rt, uint32_t tab_id) {
  if (!rt || !tab_id) return false;
  auto vit = views.find(tab_id);
  if (vit != views.end() && vit->second && rt->enabled_views.count(tab_id)) return true;
  auto vt = extension_virtual_tabs.find(tab_id);
  if (vt != extension_virtual_tabs.end() &&
      vt->second.profile_key == extension_runtime_profile_key(rt->key)) return true;
  return false;
}
static std::string extension_action_effective_title(ExtensionRuntime* rt, uint32_t tab_id) {
  ExtensionActionTabState* st = extension_action_tab_state(rt, tab_id, false);
  if (st && st->has_title) return st->title;
  if (rt && rt->action_has_title_override) return rt->action_title_override;
  return rt ? rt->action_title : "";
}
static std::string extension_action_effective_popup(ExtensionRuntime* rt, uint32_t tab_id) {
  ExtensionActionTabState* st = extension_action_tab_state(rt, tab_id, false);
  if (st && st->has_popup) return st->popup;
  if (!rt) return "";
  return rt->action_has_popup_override ? rt->action_popup_override : rt->action_popup;
}
static std::string extension_action_effective_badge_text(ExtensionRuntime* rt, uint32_t tab_id) {
  ExtensionActionTabState* st = extension_action_tab_state(rt, tab_id, false);
  if (st && st->has_badge_text) return st->badge_text;
  return rt ? rt->action_badge_text : "";
}
static std::string extension_action_effective_badge_color(ExtensionRuntime* rt, uint32_t tab_id) {
  ExtensionActionTabState* st = extension_action_tab_state(rt, tab_id, false);
  if (st && st->has_badge_color) return st->badge_color;
  return rt ? rt->action_badge_color : "[0,0,0,255]";
}
static bool extension_action_effective_icon(ExtensionRuntime* rt, uint32_t tab_id,
                                            std::string* icon_path) {
  ExtensionActionTabState* st = extension_action_tab_state(rt, tab_id, false);
  if (st && st->has_icon) {
    if (icon_path) *icon_path = st->icon_path;
    return !st->icon_path.empty();
  }
  if (icon_path) *icon_path = rt ? rt->action_icon_path : "";
  return rt ? rt->action_has_icon : false;
}
static bool extension_action_effective_enabled(ExtensionRuntime* rt, uint32_t tab_id) {
  ExtensionActionTabState* st = extension_action_tab_state(rt, tab_id, false);
  if (st && st->has_enabled) return st->enabled;
  return rt ? rt->action_enabled : false;
}
static void extension_action_rebuild_tab(ExtensionRuntime* rt, uint32_t tab_id) {
  if (!rt || !tab_id) return;
  auto vit = views.find(tab_id);
  if (vit != views.end() && vit->second && !vit->second->hidden_extension_tab)
    action_ui_rebuild_view(tab_id);
}

struct ActionBarButtonInfo {
  std::string ext_id, label, badge;
  int x = 0, y = 0, w = 0, h = 0;
  std::vector<uint8_t> icon_rgba;
  unsigned char badge_r = 0, badge_g = 0, badge_b = 0;
};
struct ActionBarWindowInfo {
  uint32_t view_id = 0;
  std::vector<ActionBarButtonInfo> buttons;
};
static std::mutex action_ui_lock;
static std::map<uint32_t, unsigned long> action_bar_xids;
static std::map<unsigned long, ActionBarWindowInfo> action_bars;
static XFontStruct* action_bar_font = nullptr;
static bool action_bar_font_tried = false;

static void action_ui_click_on_ui(uint32_t view_id, std::string ext_id,
                                  int anchor_x, int anchor_y, int anchor_w, int anchor_h,
                                  bool has_anchor);
static bool action_ui_open_popup_ui(ExtensionRuntime* rt, const std::string& url,
                                    int anchor_x, int anchor_y, int anchor_w, int anchor_h,
                                    bool has_anchor);

static std::string extension_asset_path(ExtensionRuntime* rt, const std::string& rel) {
  if (!rt || rel.empty() || rel.find("..") != std::string::npos) return "";
  std::string path = rel;
  while (!path.empty() && path[0] == '/') path.erase(0, 1);
  if (path.empty() || path.find("://") != std::string::npos) return "";
  return rt->path + "/" + path;
}

// A picture in another size, each pixel the mean of those it covers; empty if that fails
static std::string scale_png(const std::string& png, double factor, bool jpeg) {
  CefRefPtr<CefImage> image = CefImage::CreateImage();
  int w = 0, h = 0;
  if (!image || !image->AddPNG(1.0f, png.data(), png.size())) return "";
  CefRefPtr<CefBinaryValue> bitmap = image->GetAsBitmap(1.0f, CEF_COLOR_TYPE_BGRA_8888, CEF_ALPHA_TYPE_PREMULTIPLIED, w, h);
  if (!bitmap || w <= 0 || h <= 0 || bitmap->GetSize() < static_cast<size_t>(w) * h * 4) return "";
  std::vector<uint8_t> from(bitmap->GetSize());
  bitmap->GetData(from.data(), from.size(), 0);
  const int nw = std::max(1, static_cast<int>(std::lround(w * factor))), nh = std::max(1, static_cast<int>(std::lround(h * factor)));
  // one direction after the other; a pixel at an edge counts by the part of it that is covered
  auto mean = [](const std::vector<uint8_t>& in, int count, int size, int lines, int step, int line) {
    std::vector<uint8_t> out(static_cast<size_t>(count) * lines * 4);
    const int out_step = step == 4 ? 4 : lines * 4, out_line = step == 4 ? count * 4 : 4;
    const double ratio = static_cast<double>(size) / count;
    for (int i = 0; i < count; i++) {
      const double start = i * ratio, end = std::min<double>(size, start + ratio);
      for (int l = 0; l < lines; l++) {
        double sum[4] = {}, covered = 0;
        for (int k = static_cast<int>(start); k < size && k < end; k++) {
          const double part = std::min<double>(end, k + 1) - std::max<double>(start, k);
          const uint8_t* pixel = &in[static_cast<size_t>(k) * step + static_cast<size_t>(l) * line];
          for (int c = 0; c < 4; c++) sum[c] += pixel[c] * part;
          covered += part;
        }
        for (int c = 0; c < 4 && covered > 0; c++)
          out[static_cast<size_t>(i) * out_step + static_cast<size_t>(l) * out_line + c] = static_cast<uint8_t>(std::lround(sum[c] / covered));
      }
    }
    return out;
  };
  const std::vector<uint8_t> narrow = mean(from, nw, w, h, 4, w * 4);
  const std::vector<uint8_t> small = mean(narrow, nh, h, nw, nw * 4, 4);
  CefRefPtr<CefImage> result = CefImage::CreateImage();
  if (!result->AddBitmap(1.0f, nw, nh, CEF_COLOR_TYPE_BGRA_8888, CEF_ALPHA_TYPE_PREMULTIPLIED, small.data(), small.size())) return "";
  CefRefPtr<CefBinaryValue> data = jpeg ? result->GetAsJPEG(1.0f, 90, w, h) : result->GetAsPNG(1.0f, true, w, h);
  if (!data) return "";
  std::string bytes(data->GetSize(), 0);
  data->GetData(bytes.data(), bytes.size(), 0);
  return bytes;
}

static bool load_icon_rgba(const std::string& file, std::vector<uint8_t>* out,
                           int* out_w, int* out_h, int* src_w, int* src_h) {
  std::string bytes = read_text_file(file);
  if (bytes.empty()) return false;
  CefRefPtr<CefImage> image = CefImage::CreateImage();
  if (!image) return false;
  bool decoded = image->AddPNG(1.0f, bytes.data(), bytes.size());
  if (!decoded) decoded = image->AddJPEG(1.0f, bytes.data(), bytes.size());
  if (!decoded) return false;
  int pw = 0, ph = 0;
  CefRefPtr<CefBinaryValue> bitmap = image->GetAsBitmap(1.0f, CEF_COLOR_TYPE_RGBA_8888,
                                                        CEF_ALPHA_TYPE_POSTMULTIPLIED, pw, ph);
  if (!bitmap || pw <= 0 || ph <= 0) return false;
  size_t len = bitmap->GetSize();
  if (len < static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4) return false;
  std::vector<uint8_t> src(len);
  bitmap->GetData(src.data(), len, 0);
  int side = std::min(pw, ph);
  int ox = (pw - side) / 2, oy = (ph - side) / 2;
  out->assign(16 * 16 * 4, 255);
  for (int y = 0; y < 16; y++) {
    for (int x = 0; x < 16; x++) {
      int sx = ox + x * side / 16;
      int sy = oy + y * side / 16;
      const uint8_t* p = &src[(static_cast<size_t>(sy) * pw + sx) * 4];
      uint8_t r = p[0], g = p[1], b = p[2], a = p[3];
      uint8_t* d = &(*out)[(y * 16 + x) * 4];
      d[0] = static_cast<uint8_t>((r * a + 255 * (255 - a)) / 255);
      d[1] = static_cast<uint8_t>((g * a + 255 * (255 - a)) / 255);
      d[2] = static_cast<uint8_t>((b * a + 255 * (255 - a)) / 255);
      d[3] = 255;
    }
  }
  *out_w = 16;
  *out_h = 16;
  *src_w = pw;
  *src_h = ph;
  return true;
}

static bool draw_icon_rgba(Display* d, Drawable drawable, GC gc, const std::vector<uint8_t>& rgba,
                           int x, int y) {
  if (!d || rgba.size() < 16 * 16 * 4) return false;
  int screen = DefaultScreen(d);
  Visual* visual = DefaultVisual(d, screen);
  if (visual->c_class != TrueColor && visual->c_class != DirectColor) return false;
  char* data = static_cast<char*>(malloc(16 * 16 * 4));
  if (!data) return false;
  XImage* image = XCreateImage(d, visual, DefaultDepth(d, screen), ZPixmap, 0, data,
                               16, 16, 32, 0);
  if (!image) { free(data); return false; }
  for (int yy = 0; yy < 16; yy++) {
    for (int xx = 0; xx < 16; xx++) {
      const uint8_t* p = &rgba[(yy * 16 + xx) * 4];
      unsigned long pixel = (static_cast<unsigned long>(p[0]) << 16) |
                            (static_cast<unsigned long>(p[1]) << 8) |
                            static_cast<unsigned long>(p[2]);
      XPutPixel(image, xx, yy, pixel);
    }
  }
  XPutImage(d, drawable, gc, image, 0, 0, x, y, 16, 16);
  XDestroyImage(image);
  return true;
}

// What the host draws itself, its context menu and the bar of extension buttons, is laid out in
// units. Cairo and Pango draw: the X server's fonts have one size and few letters. The bar at 100 %,
// where units are pixels, is left to Xlib.
namespace cairo {
struct Surface;
struct Context;
struct Matrix;
struct Extents { double x_bearing, y_bearing, width, height, x_advance, y_advance; };
static Surface* (*xlib_surface)(Display*, Drawable, Visual*, int, int);
static Surface* (*image_surface)(int, int, int);
static Surface* (*image_surface_for)(unsigned char*, int, int, int, int);
static void (*surface_destroy)(Surface*);
static Context* (*create)(Surface*);
static void (*destroy)(Context*);
static void (*scale)(Context*, double, double);
static void (*rgb)(Context*, double, double, double);
static void (*source)(Context*, Surface*, double, double);
static void (*width)(Context*, double);
static void (*rectangle)(Context*, double, double, double, double);
static void (*move_to)(Context*, double, double);
static void (*line_to)(Context*, double, double);
static void (*fill)(Context*);
static void (*stroke)(Context*);
static void (*paint)(Context*);
static void (*font)(Context*, const char*, int, int);
static void (*font_size)(Context*, double);
static void (*show_text)(Context*, const char*);
static void (*text_extents)(Context*, const char*, Extents*);

static bool load() {
  static const bool loaded = [] {
    void* lib = dlopen("libcairo.so.2", RTLD_NOW);   // libcef needs it too
    if (!lib) return false;
    bool all = true;
    auto get = [&](auto& f, const char* name) {
      f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(dlsym(lib, name));
      all = all && f;
    };
    get(xlib_surface, "cairo_xlib_surface_create");
    get(image_surface, "cairo_image_surface_create");
    get(image_surface_for, "cairo_image_surface_create_for_data");
    get(surface_destroy, "cairo_surface_destroy");
    get(create, "cairo_create");
    get(destroy, "cairo_destroy");
    get(scale, "cairo_scale");
    get(rgb, "cairo_set_source_rgb");
    get(source, "cairo_set_source_surface");
    get(width, "cairo_set_line_width");
    get(rectangle, "cairo_rectangle");
    get(move_to, "cairo_move_to");
    get(line_to, "cairo_line_to");
    get(fill, "cairo_fill");
    get(stroke, "cairo_stroke");
    get(paint, "cairo_paint");
    get(font, "cairo_select_font_face");
    get(font_size, "cairo_set_font_size");
    get(show_text, "cairo_show_text");
    get(text_extents, "cairo_text_extents");
    if (!all) hlog("cairo_incomplete");
    return all;
  }();
  return loaded;
}

// Pango takes the letters a font lacks from others. Without it cairo draws what one font has
struct Layout;
struct Description;
static Layout* (*create_layout)(Context*);
static void (*show_layout)(Context*, Layout*);
static void (*layout_text)(Layout*, const char*, int);
static void (*layout_font)(Layout*, const Description*);
static void (*layout_size)(Layout*, int*, int*);
static int (*layout_baseline)(Layout*);
static Description* (*description)(const char*);
static void (*description_size)(Description*, double);
static void (*description_free)(Description*);
static void (*unref)(void*);

static bool load_pango() {
  static const bool loaded = [] {
    void* lib = dlopen("libpangocairo-1.0.so.0", RTLD_NOW);   // it brings the other two
    if (!lib) {
      hlog("no_pangocairo");
      return false;
    }
    bool all = true;
    auto get = [&](auto& f, const char* name) {
      f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(dlsym(lib, name));
      all = all && f;
    };
    get(create_layout, "pango_cairo_create_layout");
    get(show_layout, "pango_cairo_show_layout");
    get(layout_text, "pango_layout_set_text");
    get(layout_font, "pango_layout_set_font_description");
    get(layout_size, "pango_layout_get_size");
    get(layout_baseline, "pango_layout_get_baseline");
    get(description, "pango_font_description_from_string");
    get(description_size, "pango_font_description_set_absolute_size");
    get(description_free, "pango_font_description_free");
    get(unref, "g_object_unref");
    return all;
  }();
  return loaded;
}
// The width of the text in units, drawn with its baseline at y if there is a y
static double text(Context* cr, const std::string& text, const double* x, const double* y) {
  const int size = 12;
  if (load_pango()) {
    const double unit = 1024;
    Layout* layout = create_layout(cr);
    Description* d = description("sans-serif");
    int w = 0, h = 0;
    description_size(d, size * unit);
    layout_font(layout, d);
    layout_text(layout, text.c_str(), static_cast<int>(text.size()));
    layout_size(layout, &w, &h);
    if (y) {
      move_to(cr, *x, *y - layout_baseline(layout) / unit);
      show_layout(cr, layout);
    }
    description_free(d);
    unref(layout);
    return w / unit;
  }
  Extents extents = {};
  font(cr, "sans-serif", 0, 0);
  font_size(cr, size);
  text_extents(cr, text.c_str(), &extents);
  if (y) {
    move_to(cr, *x, *y);
    show_text(cr, text.c_str());
  }
  return extents.x_advance;
}
}  // namespace cairo

static double ui_scale() { return page_scale != 1 && cairo::load() ? page_scale : 1; }
static int ui_pixels(int units) { return static_cast<int>(std::lround(units * ui_scale())); }
static int ui_units(int pixels) { return static_cast<int>(std::floor(pixels / ui_scale())); }

// A menu item's label without the "&" before its access key; "&&" is one
static std::string ui_label(const std::string& label) {
  std::string text;
  for (size_t i = 0; i < label.size(); i++) {
    if (label[i] == '&' && ++i == label.size()) break;
    text += label[i];
  }
  return text;
}

static int ui_text_width(XFontStruct* font, const std::string& text) {
  if (cairo::load()) {
    cairo::Surface* surface = cairo::image_surface(0, 1, 1);
    cairo::Context* cr = cairo::create(surface);
    cairo::scale(cr, ui_scale(), ui_scale());
    const double width = cairo::text(cr, text, nullptr, nullptr);
    cairo::destroy(cr);
    cairo::surface_destroy(surface);
    return static_cast<int>(std::ceil(width));
  }
  if (font) return XTextWidth(font, text.c_str(), static_cast<int>(text.size()));
  return static_cast<int>(text.size()) * 7;
}

// Draws on a window of the host's, in units
class UiPainter {
 public:
  UiPainter(unsigned long xid, int w, int h, XFontStruct* font, bool any_text) : xid_(xid) {
    if (ui_scale() != 1 || (any_text && cairo::load())) {
      surface_ = cairo::xlib_surface(watch_display, xid, DefaultVisual(watch_display, DefaultScreen(watch_display)),
                                     ui_pixels(w), ui_pixels(h));
      cr_ = cairo::create(surface_);
      cairo::scale(cr_, ui_scale(), ui_scale());
      cairo::width(cr_, 1);
      return;
    }
    gc_ = XCreateGC(watch_display, xid, 0, nullptr);
    if (gc_ && font) XSetFont(watch_display, gc_, font->fid);
  }
  ~UiPainter() {
    if (cr_) cairo::destroy(cr_);
    if (surface_) cairo::surface_destroy(surface_);
    if (gc_) XFreeGC(watch_display, gc_);
    XFlush(watch_display);
  }
  UiPainter(const UiPainter&) = delete;
  UiPainter& operator=(const UiPainter&) = delete;
  bool ok() const { return gc_ || cr_; }
  void color(unsigned long pixel) {
    if (cr_) cairo::rgb(cr_, (pixel >> 16 & 255) / 255.0, (pixel >> 8 & 255) / 255.0, (pixel & 255) / 255.0);
    else XSetForeground(watch_display, gc_, pixel);
  }
  void fill(int x, int y, int w, int h) {
    if (!cr_) { XFillRectangle(watch_display, xid_, gc_, x, y, w, h); return; }
    cairo::rectangle(cr_, x, y, w, h);
    cairo::fill(cr_);
  }
  void frame(int x, int y, int w, int h) {
    if (!cr_) { XDrawRectangle(watch_display, xid_, gc_, x, y, w, h); return; }
    cairo::rectangle(cr_, x + 0.5, y + 0.5, w, h);
    cairo::stroke(cr_);
  }
  void line(int x, int y, int x2, int y2) {
    if (!cr_) { XDrawLine(watch_display, xid_, gc_, x, y, x2, y2); return; }
    cairo::move_to(cr_, x + 0.5, y + 0.5);
    cairo::line_to(cr_, x2 + 0.5, y2 + 0.5);
    cairo::stroke(cr_);
  }
  void text(int x, int y, const std::string& text) {
    if (!cr_) { XDrawString(watch_display, xid_, gc_, x, y, text.c_str(), static_cast<int>(text.size())); return; }
    const double at_x = x, at_y = y;
    cairo::text(cr_, text, &at_x, &at_y);
  }
  bool icon(const std::vector<uint8_t>& rgba, int x, int y) {
    if (!cr_) return draw_icon_rgba(watch_display, xid_, gc_, rgba, x, y);
    if (rgba.size() < 16 * 16 * 4) return false;
    std::vector<uint32_t> pixels(16 * 16);   // the icons are opaque
    for (size_t i = 0; i < pixels.size(); i++)
      pixels[i] = 0xff000000u | rgba[i * 4] << 16 | rgba[i * 4 + 1] << 8 | rgba[i * 4 + 2];
    cairo::Surface* image = cairo::image_surface_for(reinterpret_cast<unsigned char*>(pixels.data()), 0, 16, 16, 64);
    cairo::source(cr_, image, x, y);
    cairo::rectangle(cr_, x, y, 16, 16);
    cairo::fill(cr_);
    cairo::rgb(cr_, 0, 0, 0);
    cairo::surface_destroy(image);
    return true;
  }

 private:
  unsigned long xid_;
  GC gc_ = nullptr;
  cairo::Surface* surface_ = nullptr;
  cairo::Context* cr_ = nullptr;
};

static void action_bar_draw(unsigned long xid) {
  if (!watch_display || !xid) return;
  ActionBarWindowInfo info;
  {
    std::lock_guard<std::mutex> lock(action_ui_lock);
    auto it = action_bars.find(xid);
    if (it == action_bars.end()) return;
    info = it->second;
  }
  int width = 0;
  for (const auto& b : info.buttons) width = std::max(width, b.x + b.w + 4);
  if (width < 1) width = 1;
  const int height = 28;
  const int screen = DefaultScreen(watch_display);
  if (!action_bar_font_tried) {
    action_bar_font_tried = true;
    action_bar_font = XLoadQueryFont(watch_display, "fixed");
    if (!action_bar_font) action_bar_font = XLoadQueryFont(watch_display, "9x15");
  }
  UiPainter paint(xid, width, height, action_bar_font, false);
  if (!paint.ok()) return;
  paint.color(WhitePixel(watch_display, screen));
  paint.fill(0, 0, width, height);
  paint.color(BlackPixel(watch_display, screen));
  paint.frame(0, 0, width - 1, height - 1);
  for (const auto& b : info.buttons) {
    paint.frame(b.x, b.y, b.w - 1, b.h - 1);
    int baseline = b.y + b.h / 2 + 5;
    int text_x = b.x + 6;
    if (!b.icon_rgba.empty() && paint.icon(b.icon_rgba, b.x + 4, b.y + (b.h - 16) / 2)) text_x = b.x + 24;
    paint.text(text_x, baseline, b.label);
    if (b.badge.empty()) continue;
    paint.color((static_cast<unsigned long>(b.badge_r) << 16) | (static_cast<unsigned long>(b.badge_g) << 8) |
                static_cast<unsigned long>(b.badge_b));
    int bx = b.x + b.w - static_cast<int>(b.badge.size()) * 7 - 8;
    paint.fill(bx, b.y + 4, static_cast<int>(b.badge.size()) * 7 + 4, 14);
    paint.color(WhitePixel(watch_display, screen));
    paint.text(bx + 2, baseline - 2, b.badge);
    paint.color(BlackPixel(watch_display, screen));
  }
}

static void action_ui_rebuild_view(uint32_t view_id) {
  if (!watch_display) return;
  auto vit = views.find(view_id);
  if (vit == views.end() || !vit->second || vit->second->hidden_extension_tab) return;
  View* v = vit->second;
  std::vector<ActionBarButtonInfo> buttons;
  int cursor = 4;
  for (const auto& kv : v->extensions) {
    if (!kv.second.enabled) continue;
    auto rit = extension_runtimes.find(extension_runtime_key(v, kv.first));
    if (rit == extension_runtimes.end()) continue;
    ExtensionRuntime* rt = rit->second.get();
    if (!rt->has_action || !extension_action_effective_enabled(rt, view_id)) continue;
    std::string label = extension_action_effective_title(rt, view_id);
    if (label.empty()) label = rt->id;
    if (label.size() > 32) label.resize(32);
    ActionBarButtonInfo b;
    b.ext_id = rt->id;
    b.label = label;
    b.badge = extension_action_effective_badge_text(rt, view_id);
    std::string icon_path;
    bool has_icon = extension_action_effective_icon(rt, view_id, &icon_path);
    if (has_icon && !icon_path.empty()) {
      std::string icon_file = extension_asset_path(rt, icon_path);
      int iw = 0, ih = 0, sw = 0, sh = 0;
      if (load_icon_rgba(icon_file, &b.icon_rgba, &iw, &ih, &sw, &sh)) {
        hlog("action_icon_loaded ext=%s file=%s width=%d height=%d src=%dx%d", rt->id.c_str(),
             icon_file.c_str(), iw, ih, sw, sh);
      } else {
        b.icon_rgba.clear();
        hlog("action_icon_missing ext=%s file=%s", rt->id.c_str(), icon_file.c_str());
      }
    }
    std::string badge_color = extension_action_effective_badge_color(rt, view_id);
    unsigned int br = 0, bgc = 0, bb = 0, ba = 255;
    if (sscanf(badge_color.c_str(), "[%u,%u,%u,%u]", &br, &bgc, &bb, &ba) >= 3) {
      b.badge_r = static_cast<unsigned char>(std::min<unsigned int>(br, 255));
      b.badge_g = static_cast<unsigned char>(std::min<unsigned int>(bgc, 255));
      b.badge_b = static_cast<unsigned char>(std::min<unsigned int>(bb, 255));
    }
    int text_x = 6 + (!b.icon_rgba.empty() ? 18 : 0);
    int badge_w = b.badge.empty() ? 0 : static_cast<int>(b.badge.size()) * 7 + 8;
    int w = std::max(60, text_x + static_cast<int>(label.size()) * 7 + badge_w + 8);
    b.x = cursor;
    b.y = 2;
    b.w = w;
    b.h = 24;
    buttons.push_back(b);
    cursor += w + 4;
  }
  unsigned long xid = 0;
  {
    std::lock_guard<std::mutex> lock(action_ui_lock);
    auto xit = action_bar_xids.find(view_id);
    if (xit != action_bar_xids.end()) xid = xit->second;
  }
  if (buttons.empty()) {
    if (xid) {
      {
        std::lock_guard<std::mutex> lock(action_ui_lock);
        action_bar_xids.erase(view_id);
        action_bars.erase(xid);
      }
      XDestroyWindow(watch_display, xid);
      XFlush(watch_display);
    }
    return;
  }
  int parent_x = 0, parent_y = 0;
  Window child = 0;
  if (v->parent_xid) {
    XTranslateCoordinates(watch_display, v->parent_xid,
                          DefaultRootWindow(watch_display), 0, 0,
                          &parent_x, &parent_y, &child);
  }
  const int width = ui_pixels(cursor), height = ui_pixels(28);
  int bar_x = parent_x;
  int bar_y = parent_y > height + 4 ? parent_y - height - 4 : parent_y;
  if (!xid) {
    xid = XCreateSimpleWindow(watch_display, DefaultRootWindow(watch_display),
                              bar_x, bar_y, width, height, 1,
                              BlackPixel(watch_display, DefaultScreen(watch_display)),
                              WhitePixel(watch_display, DefaultScreen(watch_display)));
    XStoreName(watch_display, xid, "WV2 Action Bar");
    XSelectInput(watch_display, xid, ExposureMask | ButtonPressMask | StructureNotifyMask);
    XMapWindow(watch_display, xid);
  } else {
    XMoveResizeWindow(watch_display, xid, bar_x, bar_y, width, height);
  }
  {
    std::lock_guard<std::mutex> lock(action_ui_lock);
    action_bar_xids[view_id] = xid;
    action_bars[xid] = {view_id, buttons};
  }
  XFlush(watch_display);
  action_bar_draw(xid);
  hlog("action_bar_ready view=%u xid=%lu width=%d", view_id, xid, width);
  for (const auto& b : buttons) {
    hlog("action_button view=%u xid=%lu ext=%s x=%d y=%d w=%d h=%d label=%s",
         view_id, xid, b.ext_id.c_str(), ui_pixels(b.x), ui_pixels(b.y), ui_pixels(b.w), ui_pixels(b.h), b.label.c_str());
    int sx = b.x, sy = b.y;
    Window child = 0;
    XTranslateCoordinates(watch_display, xid, DefaultRootWindow(watch_display),
                          ui_pixels(b.x), ui_pixels(b.y), &sx, &sy, &child);
    char color_buf[16];
    snprintf(color_buf, sizeof(color_buf), "#%02x%02x%02x",
             b.badge_r, b.badge_g, b.badge_b);
    hlog("action_button_state view=%u xid=%lu ext=%s screen_x=%d screen_y=%d w=%d h=%d label=%s badge=%s badge_color=%s",
         view_id, xid, b.ext_id.c_str(), sx, sy, ui_pixels(b.w), ui_pixels(b.h), b.label.c_str(),
         b.badge.c_str(), color_buf);
  }
}

static void action_ui_destroy_view(uint32_t view_id) {
  unsigned long xid = 0;
  {
    std::lock_guard<std::mutex> lock(action_ui_lock);
    auto it = action_bar_xids.find(view_id);
    if (it != action_bar_xids.end()) {
      xid = it->second;
      action_bar_xids.erase(it);
      action_bars.erase(xid);
    }
  }
  if (xid && watch_display) {
    XDestroyWindow(watch_display, xid);
    XFlush(watch_display);
  }
}

static void action_ui_close_popups_for_runtime(const std::string& key) {
  std::vector<uint32_t> ids;
  for (const auto& kv : views) {
    View* v = kv.second;
    if (v && v->action_popup_view && v->action_popup_ext_key == key) ids.push_back(v->id);
  }
  for (uint32_t id : ids) {
    auto vit = views.find(id);
    if (vit != views.end() && vit->second && vit->second->browser)
      vit->second->browser->GetHost()->CloseBrowser(true);
  }
}

struct ContextMenuOverlayNode {
  int command_id = 0;
  int kind = 0;  // 0 command, 1 check, 2 radio, 3 separator, 4 submenu
  bool enabled = true, checked = false;
  std::string label, icon_path;
  std::vector<uint8_t> icon_rgba;
  std::vector<ContextMenuOverlayNode> children;
};
struct ContextMenuOverlayRow {
  int y = 0, h = 0, command_id = 0, kind = 0;
  bool enabled = true, checked = false;
  std::string label, icon_path;
  std::vector<uint8_t> icon_rgba;
  std::vector<ContextMenuOverlayNode> children;
};
struct ContextMenuOverlayWindow {
  unsigned long xid = 0;
  uint32_t view_id = 0;
  int x = 0, y = 0;   // on the screen, in pixels; all in it is in units
  int w = 0, h = 0, hover = -1;
  int indicator_x = -1, icon_x = -1, text_x = 10;
  bool is_root = true;
  std::vector<ContextMenuOverlayRow> rows;
};
static std::mutex context_menu_ui_lock;
static std::map<unsigned long, std::shared_ptr<ContextMenuOverlayWindow>> context_menu_windows;
static unsigned long context_menu_grab_xid = 0;
static XFontStruct* context_menu_font = nullptr;
static bool context_menu_font_tried = false;

static int context_menu_text_width(const std::string& text) {
  if (!context_menu_font_tried) {
    context_menu_font_tried = true;
    context_menu_font = XLoadQueryFont(watch_display, "fixed");
    if (!context_menu_font) context_menu_font = XLoadQueryFont(watch_display, "9x15");
  }
  return ui_text_width(context_menu_font, text);
}
static unsigned long context_menu_hover_pixel() {
  static bool tried = false;
  static unsigned long px = 0;
  if (!tried && watch_display) {
    tried = true;
    XColor c;
    memset(&c, 0, sizeof(c));
    c.red = 0xD800; c.green = 0xE800; c.blue = 0xFFFF;
    c.flags = DoRed | DoGreen | DoBlue;
    if (XAllocColor(watch_display, DefaultColormap(watch_display, DefaultScreen(watch_display)), &c))
      px = c.pixel;
  }
  return px;
}
static unsigned long context_menu_disabled_pixel() {
  static bool tried = false;
  static unsigned long px = 0;
  if (!tried && watch_display) {
    tried = true;
    XColor c;
    memset(&c, 0, sizeof(c));
    c.red = 0x8888; c.green = 0x8888; c.blue = 0x8888;
    c.flags = DoRed | DoGreen | DoBlue;
    if (XAllocColor(watch_display, DefaultColormap(watch_display, DefaultScreen(watch_display)), &c))
      px = c.pixel;
  }
  return px;
}

struct NativeMenuIconCanvas {
  std::vector<uint8_t> px;
  NativeMenuIconCanvas() : px(16 * 16 * 4, 255) {
    for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
  }
  void set(int x, int y, uint8_t r, uint8_t g, uint8_t b) {
    if (x < 0 || x > 15 || y < 0 || y > 15) return;
    size_t i = (static_cast<size_t>(y) * 16 + x) * 4;
    px[i] = r; px[i + 1] = g; px[i + 2] = b; px[i + 3] = 255;
  }
  void rect(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b) {
    for (int yy = y; yy < y + h; yy++)
      for (int xx = x; xx < x + w; xx++) set(xx, yy, r, g, b);
  }
  void line(int x0, int y0, int x1, int y1, uint8_t r, uint8_t g, uint8_t b) {
    int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
      set(x0, y0, r, g, b);
      if (x0 == x1 && y0 == y1) break;
      int e2 = 2 * err;
      if (e2 >= dy) { err += dy; x0 += sx; }
      if (e2 <= dx) { err += dx; y0 += sy; }
    }
  }
  void thick_line(int x0, int y0, int x1, int y1, uint8_t r, uint8_t g, uint8_t b) {
    line(x0, y0, x1, y1, r, g, b);
    line(x0 + 1, y0, x1 + 1, y1, r, g, b);
    line(x0, y0 + 1, x1, y1 + 1, r, g, b);
  }
  void ring(int cx, int cy, int rad, uint8_t r, uint8_t g, uint8_t b) {
    int r2 = rad * rad;
    for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) {
      int dx = x - cx, dy = y - cy;
      int d = dx * dx + dy * dy;
      if (d <= r2 && d >= r2 - 2 * rad) set(x, y, r, g, b);
    }
  }
};

static bool context_menu_native_icon_for(const std::string& action, std::vector<uint8_t>* out) {
  if (!out || action.empty()) return false;
  NativeMenuIconCanvas c;
  const uint8_t dark[3] = {50, 50, 50};
  const uint8_t blue[3] = {45, 105, 205};
  const uint8_t light[3] = {120, 170, 235};
  const uint8_t green[3] = {45, 150, 75};
  const uint8_t red[3] = {205, 55, 55};
  const uint8_t gray[3] = {145, 145, 145};
  const uint8_t orange[3] = {235, 145, 35};
  const uint8_t yellow[3] = {245, 205, 50};
  const uint8_t white[3] = {255, 255, 255};
  const uint8_t brown[3] = {155, 105, 65};
  auto arrow = [&](bool forward, const uint8_t col[3]) {
    if (!forward) {
      c.rect(7, 7, 7, 3, col[0], col[1], col[2]);
      for (int i = 0; i < 6; i++) {
        int h = i + 1;
        c.rect(2 + i, 8 - (h - 1), 1, 2 * h - 1, col[0], col[1], col[2]);
      }
    } else {
      c.rect(2, 7, 7, 3, col[0], col[1], col[2]);
      for (int i = 0; i < 6; i++) {
        int h = i + 1;
        c.rect(13 - i, 8 - (h - 1), 1, 2 * h - 1, col[0], col[1], col[2]);
      }
    }
  };
  if (action == "back") {
    arrow(false, blue);
  } else if (action == "forward") {
    arrow(true, blue);
  } else if (action == "reload" || action == "reload_nocache") {
    c.ring(8, 8, 5, blue[0], blue[1], blue[2]);
    c.rect(9, 2, 5, 2, orange[0], orange[1], orange[2]);
    c.rect(12, 3, 2, 5, orange[0], orange[1], orange[2]);
    if (action == "reload_nocache") c.rect(7, 7, 2, 2, yellow[0], yellow[1], yellow[2]);
  } else if (action == "stop") {
    c.thick_line(3, 3, 12, 12, red[0], red[1], red[2]);
    c.thick_line(12, 3, 3, 12, red[0], red[1], red[2]);
  } else if (action == "undo" || action == "redo") {
    arrow(action == "redo", blue);
    c.line(3, 13, 12, 13, green[0], green[1], green[2]);
    c.line(3, 12, 3, 13, green[0], green[1], green[2]);
    c.line(12, 12, 12, 13, green[0], green[1], green[2]);
  } else if (action == "print") {
    c.rect(5, 2, 6, 5, white[0], white[1], white[2]);
    c.rect(5, 2, 6, 1, dark[0], dark[1], dark[2]);
    c.rect(3, 6, 10, 6, gray[0], gray[1], gray[2]);
    c.rect(5, 10, 6, 4, white[0], white[1], white[2]);
    c.rect(11, 8, 2, 2, green[0], green[1], green[2]);
  } else if (action == "save_as") {
    c.rect(2, 2, 12, 12, blue[0], blue[1], blue[2]);
    c.rect(4, 3, 8, 5, white[0], white[1], white[2]);
    c.rect(5, 4, 6, 2, gray[0], gray[1], gray[2]);
    c.rect(4, 9, 8, 4, white[0], white[1], white[2]);
  } else if (action == "view_source") {
    c.rect(3, 2, 10, 12, white[0], white[1], white[2]);
    c.line(3, 2, 12, 2, dark[0], dark[1], dark[2]);
    c.line(12, 2, 12, 13, dark[0], dark[1], dark[2]);
    c.line(3, 13, 12, 13, dark[0], dark[1], dark[2]);
    c.line(3, 2, 3, 13, dark[0], dark[1], dark[2]);
    c.rect(5, 4, 6, 1, blue[0], blue[1], blue[2]);
    c.rect(5, 6, 5, 1, blue[0], blue[1], blue[2]);
    c.line(4, 10, 6, 8, orange[0], orange[1], orange[2]);
    c.line(6, 8, 4, 6, orange[0], orange[1], orange[2]);
    c.line(11, 10, 9, 8, orange[0], orange[1], orange[2]);
    c.line(9, 8, 11, 6, orange[0], orange[1], orange[2]);
  } else if (action == "inspect" || action == "find") {
    c.ring(7, 7, 4, blue[0], blue[1], blue[2]);
    c.thick_line(10, 10, 14, 14, gray[0], gray[1], gray[2]);
    if (action == "inspect") c.rect(6, 6, 3, 3, light[0], light[1], light[2]);
  } else if (action == "cast") {
    c.rect(2, 3, 12, 8, blue[0], blue[1], blue[2]);
    c.rect(4, 5, 8, 4, white[0], white[1], white[2]);
    c.rect(2, 12, 6, 2, gray[0], gray[1], gray[2]);
    c.rect(3, 9, 2, 2, orange[0], orange[1], orange[2]);
    c.rect(2, 7, 2, 2, orange[0], orange[1], orange[2]);
  } else if (action == "open_link" || action == "copy_link") {
    c.ring(5, 10, 3, blue[0], blue[1], blue[2]);
    c.ring(10, 5, 3, gray[0], gray[1], gray[2]);
    c.thick_line(5, 8, 10, 3, dark[0], dark[1], dark[2]);
  } else if (action == "cut") {
    c.line(4, 3, 12, 12, gray[0], gray[1], gray[2]);
    c.line(12, 3, 4, 12, gray[0], gray[1], gray[2]);
    c.ring(4, 12, 2, red[0], red[1], red[2]);
    c.ring(12, 12, 2, red[0], red[1], red[2]);
  } else if (action == "copy") {
    c.rect(4, 2, 8, 10, light[0], light[1], light[2]);
    c.rect(2, 5, 8, 9, blue[0], blue[1], blue[2]);
    c.rect(3, 6, 6, 7, white[0], white[1], white[2]);
  } else if (action == "paste") {
    c.rect(3, 3, 10, 12, brown[0], brown[1], brown[2]);
    c.rect(4, 5, 8, 8, white[0], white[1], white[2]);
    c.rect(5, 2, 6, 3, gray[0], gray[1], gray[2]);
  } else if (action == "delete") {
    c.rect(4, 5, 8, 9, gray[0], gray[1], gray[2]);
    c.rect(3, 4, 10, 2, red[0], red[1], red[2]);
    c.rect(6, 3, 4, 1, red[0], red[1], red[2]);
    c.line(6, 7, 6, 12, dark[0], dark[1], dark[2]);
    c.line(9, 7, 9, 12, dark[0], dark[1], dark[2]);
  } else if (action == "select_all") {
    for (int i = 2; i < 14; i += 3) {
      c.rect(i, 2, 2, 1, blue[0], blue[1], blue[2]);
      c.rect(i, 13, 2, 1, blue[0], blue[1], blue[2]);
      c.rect(2, i, 1, 2, blue[0], blue[1], blue[2]);
      c.rect(13, i, 1, 2, blue[0], blue[1], blue[2]);
    }
    c.line(4, 12, 8, 4, green[0], green[1], green[2]);
    c.line(8, 4, 12, 12, green[0], green[1], green[2]);
    c.line(5, 9, 11, 9, green[0], green[1], green[2]);
  } else if (action == "spellcheck") {
    c.thick_line(2, 8, 6, 12, green[0], green[1], green[2]);
    c.thick_line(6, 12, 13, 3, green[0], green[1], green[2]);
  } else {
    return false;
  }
  *out = std::move(c.px);
  return true;
}

static std::string context_menu_normalize_label(const std::string& label) {
  std::string s;
  for (char ch : label) if (ch != '&') s.push_back(ch);
  const std::string ellipsis = "\xE2\x80\xA6";
  size_t pos;
  while ((pos = s.find(ellipsis)) != std::string::npos) s.erase(pos, ellipsis.size());
  for (char& ch : s) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(0, 1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '.' || s.back() == '\t')) s.pop_back();
  return s;
}

static std::string context_menu_native_action_for(int command_id, const std::string& label) {
  switch (command_id) {
    case MENU_ID_BACK: case 33000: return "back";
    case MENU_ID_FORWARD: case 33001: return "forward";
    case MENU_ID_RELOAD: case 33002: return "reload";
    case MENU_ID_RELOAD_NOCACHE: case 33003: return "reload_nocache";
    case MENU_ID_STOPLOAD: case 33004: return "stop";
    case MENU_ID_PRINT: case 35003: return "print";
    case 35002: return "view_source";
    case 35004: return "save_as";
    case 35011: return "cast";
    case 50162: return "inspect";
    case MENU_ID_UNDO: return "undo";
    case MENU_ID_REDO: return "redo";
    case MENU_ID_CUT: return "cut";
    case MENU_ID_COPY: return "copy";
    case MENU_ID_PASTE: return "paste";
    case MENU_ID_PASTE_MATCH_STYLE: return "paste_match_style";
    case MENU_ID_DELETE: return "delete";
    case MENU_ID_SELECT_ALL: return "select_all";
    case MENU_ID_FIND: return "find";
    default: break;
  }
  std::string n = context_menu_normalize_label(label);
  if (n.empty()) return "";
  if (n == "back") return "back";
  if (n == "forward") return "forward";
  if (n == "reload" || n == "reload this page") return "reload";
  if (n == "reload without caching" || n == "reload ignoring cache") return "reload_nocache";
  if (n == "stop") return "stop";
  if (n == "undo") return "undo";
  if (n == "redo") return "redo";
  if (n == "cut") return "cut";
  if (n == "copy") return "copy";
  if (n == "paste") return "paste";
  if (n == "paste and match style") return "paste_match_style";
  if (n == "delete") return "delete";
  if (n == "select all") return "select_all";
  if (n == "print" || n == "print...") return "print";
  if (n == "view page source" || n == "view source") return "view_source";
  if (n == "save as" || n == "save page as") return "save_as";
  if (n == "cast") return "cast";
  if (n == "inspect") return "inspect";
  if (n == "find" || n == "find in page") return "find";
  if (n == "add to dictionary" || n == "spellcheck" || n == "check spelling") return "spellcheck";
  if (n.find("open link") != std::string::npos) return "open_link";
  if (n.find("copy link") != std::string::npos) return "copy_link";
  return "";
}

static std::vector<ContextMenuOverlayNode> context_menu_nodes_from_model(
    CefRefPtr<CefMenuModel> model, const std::map<int, std::string>& icons,
    const std::set<int>& extension_command_ids,
    std::map<int, std::string>* native_actions, int depth) {
  std::vector<ContextMenuOverlayNode> out;
  if (!model || depth > 8) return out;
  size_t count = model->GetCount();
  for (size_t i = 0; i < count; i++) {
    if (!model->IsVisibleAt(i)) continue;
    ContextMenuOverlayNode node;
    node.command_id = model->GetCommandIdAt(i);
    node.label = model->GetLabelAt(i).ToString();
    const bool of_app = node.command_id > APP_MENU_COMMAND_FIRST;
    node.enabled = of_app ? app_menu_enabled.count(node.command_id) != 0 : model->IsEnabledAt(i);
    node.checked = of_app ? app_menu_checked.count(node.command_id) != 0 : model->IsCheckedAt(i);
    CefMenuModel::MenuItemType type = model->GetTypeAt(i);
    switch (type) {
      case MENUITEMTYPE_CHECK: node.kind = 1; break;
      case MENUITEMTYPE_RADIO: node.kind = 2; break;
      case MENUITEMTYPE_SEPARATOR: node.kind = 3; break;
      case MENUITEMTYPE_SUBMENU: node.kind = 4; break;
      default: node.kind = 0; break;
    }
    bool ext_icon_loaded = false;
    auto iit = icons.find(node.command_id);
    if (iit != icons.end() && !iit->second.empty()) {
      node.icon_path = iit->second;
      int iw = 0, ih = 0, sw = 0, sh = 0;
      if (load_icon_rgba(node.icon_path, &node.icon_rgba, &iw, &ih, &sw, &sh)) {
        ext_icon_loaded = true;
        hlog("context_menu_icon_loaded cmd=%d file=%s width=%d height=%d src=%dx%d",
             node.command_id, node.icon_path.c_str(), iw, ih, sw, sh);
      } else {
        node.icon_rgba.clear();
        hlog("context_menu_icon_missing cmd=%d file=%s", node.command_id, node.icon_path.c_str());
      }
    }
    if (!ext_icon_loaded && node.kind != 3) {
      bool is_ext = extension_command_ids.count(node.command_id) > 0 ||
                    (node.command_id >= 26500 && node.command_id < 28500);
      if (!is_ext) {
        std::string action = context_menu_native_action_for(node.command_id, node.label);
        if (!action.empty()) {
          if (native_actions) (*native_actions)[node.command_id] = action;
          std::vector<uint8_t> icon;
          if (context_menu_native_icon_for(action, &icon)) {
            node.icon_rgba = std::move(icon);
            hlog("context_menu_native_icon cmd=%d action=%s", node.command_id, action.c_str());
          }
        }
      }
    }
    if (node.kind == 4) {
      CefRefPtr<CefMenuModel> sub = model->GetSubMenuAt(i);
      node.children = context_menu_nodes_from_model(sub, icons, extension_command_ids,
                                                    native_actions, depth + 1);
    }
    out.push_back(std::move(node));
  }
  return out;
}

static void context_menu_build_rows(const std::vector<ContextMenuOverlayNode>& nodes,
                                    ContextMenuOverlayWindow* win) {
  bool has_icon = false, has_indicator = false, has_submenu = false;
  int max_label = 0;
  for (const auto& n : nodes) {
    if (n.kind == 3) continue;
    if (!n.icon_rgba.empty()) has_icon = true;
    if (n.kind == 1 || n.kind == 2) has_indicator = true;
    if (n.kind == 4) has_submenu = true;
    max_label = std::max(max_label, context_menu_text_width(ui_label(n.label)));
  }
  win->indicator_x = has_indicator ? 8 : -1;
  win->icon_x = has_icon ? (8 + (has_indicator ? 16 : 0)) : -1;
  win->text_x = 8 + (has_indicator ? 16 : 0) + (has_icon ? 20 : 0);
  int w = win->text_x + max_label + (has_submenu ? 16 : 0) + 12;
  if (w < 160) w = 160;
  win->w = w;
  int y = 4;
  win->rows.clear();
  for (const auto& n : nodes) {
    ContextMenuOverlayRow r;
    r.command_id = n.command_id;
    r.kind = n.kind;
    r.enabled = n.enabled;
    r.checked = n.checked;
    r.label = n.label;
    r.icon_path = n.icon_path;
    r.icon_rgba = n.icon_rgba;
    r.children = n.children;
    r.y = y;
    r.h = n.kind == 3 ? 8 : 24;
    y += r.h;
    win->rows.push_back(std::move(r));
  }
  win->h = y + 4;
}

static void context_menu_overlay_draw(unsigned long xid) {
  if (!watch_display || !xid) return;
  std::shared_ptr<ContextMenuOverlayWindow> win;
  {
    std::lock_guard<std::mutex> lock(context_menu_ui_lock);
    auto it = context_menu_windows.find(xid);
    if (it == context_menu_windows.end()) return;
    win = it->second;
  }
  if (!win) return;
  int screen = DefaultScreen(watch_display);
  if (!context_menu_font_tried) context_menu_text_width("");
  UiPainter paint(xid, win->w, win->h, context_menu_font, true);
  if (!paint.ok()) return;
  paint.color(WhitePixel(watch_display, screen));
  paint.fill(0, 0, win->w, win->h);
  paint.color(BlackPixel(watch_display, screen));
  paint.frame(0, 0, win->w - 1, win->h - 1);
  for (size_t i = 0; i < win->rows.size(); i++) {
    const auto& row = win->rows[i];
    if (row.kind == 3) {
      paint.color(BlackPixel(watch_display, screen));
      paint.line(6, row.y + row.h / 2, win->w - 6, row.y + row.h / 2);
      continue;
    }
    if (static_cast<int>(i) == win->hover) {
      unsigned long hp = context_menu_hover_pixel();
      if (hp) {
        paint.color(hp);
        paint.fill(1, row.y, win->w - 2, row.h);
      }
    }
    unsigned long fg = row.enabled ? BlackPixel(watch_display, screen)
                                   : context_menu_disabled_pixel();
    if (!fg) fg = BlackPixel(watch_display, screen);
    paint.color(fg);
    if (win->indicator_x >= 0) {
      int iy = row.y + (row.h - 12) / 2;
      paint.frame(win->indicator_x, iy, 11, 11);
      if (row.kind == 1 && row.checked) {
        paint.line(win->indicator_x + 2, iy + 6,
                  win->indicator_x + 5, iy + 9);
        paint.line(win->indicator_x + 5, iy + 9,
                  win->indicator_x + 9, iy + 2);
      } else if (row.kind == 2 && row.checked) {
        paint.fill(win->indicator_x + 3, iy + 3, 6, 6);
      }
    }
    if (win->icon_x >= 0 && !row.icon_rgba.empty()) {
      paint.icon(row.icon_rgba, win->icon_x, row.y + (row.h - 16) / 2);
      paint.color(fg);
    }
    int baseline = row.y + row.h / 2 + 5;
    paint.text(win->text_x, baseline, ui_label(row.label));
    if (row.kind == 4)
      paint.text(win->w - 14, baseline, ">");
  }
}

static void context_menu_overlay_grab(unsigned long xid) {
  if (!watch_display || !xid) return;
  if (context_menu_grab_xid) XUngrabPointer(watch_display, CurrentTime);
  context_menu_grab_xid = xid;
  int grab_rc = XGrabPointer(watch_display, xid, False,
                             ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                             GrabModeAsync, GrabModeAsync, None, None, CurrentTime);
  hlog("context_menu_overlay_grab xid=%lu rc=%d", xid, grab_rc);
  XFlush(watch_display);
}

static std::shared_ptr<ContextMenuOverlayWindow> context_menu_overlay_create(
    uint32_t view_id, std::vector<ContextMenuOverlayNode> nodes, int x, int y, bool is_root) {
  if (!watch_display || nodes.empty()) return nullptr;
  auto win = std::make_shared<ContextMenuOverlayWindow>();
  win->view_id = view_id;
  win->is_root = is_root;
  context_menu_build_rows(nodes, win.get());
  int screen_w = DisplayWidth(watch_display, DefaultScreen(watch_display));
  int screen_h = DisplayHeight(watch_display, DefaultScreen(watch_display));
  if (x < 0) x = 0;
  if (y < 0) y = 0;
  const int w = ui_pixels(win->w), h = ui_pixels(win->h);
  if (x + w > screen_w) x = std::max(0, screen_w - w);
  if (y + h > screen_h) y = std::max(0, screen_h - h);
  win->x = x;
  win->y = y;
  int screen = DefaultScreen(watch_display);
  unsigned long xid = XCreateSimpleWindow(
      watch_display, DefaultRootWindow(watch_display), x, y, w, h, 1,
      BlackPixel(watch_display, screen), WhitePixel(watch_display, screen));
  if (!xid) return nullptr;
  XStoreName(watch_display, xid, "WV2 Context Menu");
  XSetWindowAttributes attrs;
  memset(&attrs, 0, sizeof(attrs));
  attrs.override_redirect = True;
  XChangeWindowAttributes(watch_display, xid, CWOverrideRedirect, &attrs);
  XSelectInput(watch_display, xid, ExposureMask | ButtonPressMask | PointerMotionMask |
                                  KeyPressMask | StructureNotifyMask);
  win->xid = xid;
  {
    std::lock_guard<std::mutex> lock(context_menu_ui_lock);
    context_menu_windows[xid] = win;
  }
  XMapWindow(watch_display, xid);
  XFlush(watch_display);
  int icon_count = 0;
  for (const auto& row : win->rows)
    if (row.kind != 3 && !row.icon_rgba.empty()) icon_count++;
  if (is_root) {
    hlog("context_menu_overlay_open view=%u xid=%lu x=%d y=%d w=%d h=%d items=%zu icons=%d",
         view_id, xid, x, y, w, h, win->rows.size(), icon_count);
  } else {
    hlog("context_menu_overlay_submenu_open view=%u xid=%lu x=%d y=%d w=%d h=%d",
         view_id, xid, x, y, w, h);
  }
  int index = 0;
  for (const auto& row : win->rows) {
    if (row.kind == 3) continue;
    hlog("context_menu_overlay_item xid=%lu view=%u index=%d cmd=%d kind=%d x=0 y=%d w=%d h=%d has_icon=%d label=%s",
         xid, view_id, index, row.command_id, row.kind, ui_pixels(row.y), w, ui_pixels(row.h),
         row.icon_rgba.empty() ? 0 : 1, row.label.c_str());
    hlog("context_menu_overlay_text view=%u index=%d text=%s", view_id, index, ui_label(row.label).c_str());
    index++;
  }
  context_menu_overlay_draw(xid);
  return win;
}

static void context_menu_overlay_close_all() {
  std::vector<unsigned long> xids;
  {
    std::lock_guard<std::mutex> lock(context_menu_ui_lock);
    for (const auto& kv : context_menu_windows) xids.push_back(kv.first);
    context_menu_windows.clear();
  }
  if (!watch_display) return;
  if (context_menu_grab_xid) {
    XUngrabPointer(watch_display, CurrentTime);
    context_menu_grab_xid = 0;
  }
  for (unsigned long xid : xids) XDestroyWindow(watch_display, xid);
  if (!xids.empty()) XFlush(watch_display);
}

static void context_menu_overlay_remove_submenus() {
  std::vector<unsigned long> xids;
  {
    std::lock_guard<std::mutex> lock(context_menu_ui_lock);
    for (auto it = context_menu_windows.begin(); it != context_menu_windows.end();) {
      if (it->second && !it->second->is_root) {
        xids.push_back(it->first);
        it = context_menu_windows.erase(it);
      } else {
        ++it;
      }
    }
  }
  if (!watch_display) return;
  if (context_menu_grab_xid) {
    XUngrabPointer(watch_display, CurrentTime);
    context_menu_grab_xid = 0;
  }
  for (unsigned long xid : xids) XDestroyWindow(watch_display, xid);
  if (!xids.empty()) XFlush(watch_display);
}

static bool context_menu_overlay_show(uint32_t view_id,
                                      std::vector<ContextMenuOverlayNode> nodes,
                                      int x, int y) {
  if (!watch_display || nodes.empty()) return false;
  context_menu_overlay_close_all();
  auto win = context_menu_overlay_create(view_id, std::move(nodes), x, y, true);
  if (!win) return false;
  context_menu_overlay_grab(win->xid);
  return true;
}

static void context_menu_overlay_handle_press(std::shared_ptr<ContextMenuOverlayWindow> win,
                                              int x, int y, int button) {
  if (!win) return;
  x = ui_units(x);
  y = ui_units(y);
  hlog("context_menu_overlay_press xid=%lu x=%d y=%d button=%d w=%d h=%d",
       win->xid, x, y, button, win->w, win->h);
  if (button != Button1 || x < 0 || y < 0 || x >= win->w || y >= win->h) {
    context_menu_overlay_close_all();
    return;
  }
  int row_index = -1;
  for (size_t i = 0; i < win->rows.size(); i++) {
    if (y >= win->rows[i].y && y < win->rows[i].y + win->rows[i].h) {
      row_index = static_cast<int>(i);
      break;
    }
  }
  if (row_index < 0) return;
  const ContextMenuOverlayRow row = win->rows[row_index];
  hlog("context_menu_overlay_row xid=%lu idx=%d kind=%d enabled=%d checked=%d label=%s",
       win->xid, row_index, row.kind, row.enabled ? 1 : 0, row.checked ? 1 : 0, row.label.c_str());
  if (row.kind == 3 || !row.enabled) return;
  if (row.kind == 4 && !row.children.empty()) {
    context_menu_overlay_remove_submenus();
    int sx = win->x + ui_pixels(win->w - 4);
    int sy = win->y + ui_pixels(row.y);
    auto sub = context_menu_overlay_create(win->view_id, row.children, sx, sy, false);
    if (sub) context_menu_overlay_grab(sub->xid);
    return;
  }
  uint32_t view_id = win->view_id;
  int command_id = row.command_id;
  std::string label = row.label;
  hlog("context_menu_overlay_select view=%u xid=%lu cmd=%d label=%s",
       view_id, win->xid, command_id, label.c_str());
  context_menu_overlay_close_all();
  CefPostTask(TID_UI, base::BindOnce([](uint32_t vid, int cmd) {
    execute_context_menu_command(vid, cmd);
  }, view_id, command_id));
}

static CefRefPtr<CefValue> extension_value_for_dict(CefRefPtr<CefDictionaryValue> dict) {
  CefRefPtr<CefValue> value = CefValue::Create();
  if (dict) value->SetDictionary(dict);
  return value;
}

static std::string extension_dict_json(CefRefPtr<CefDictionaryValue> dict) {
  if (!dict) return "{}";
  CefRefPtr<CefValue> value = CefValue::Create();
  value->SetDictionary(dict->Copy(false));
  return CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString();
}

static void extension_load_storage(ExtensionRuntime* rt) {
  rt->storage_local = CefDictionaryValue::Create();
  rt->storage_sync = CefDictionaryValue::Create();
  rt->storage_session = CefDictionaryValue::Create();
  if (rt->in_private) return;
  std::string dir = g_profile_root + "/" + safe_profile_dir(rt->profile_name) + "/Extensions";
  make_dirs(dir);
  rt->storage_file = dir + "/" + rt->id + ".storage.json";
  std::string text = read_text_file(rt->storage_file);
  if (text.empty()) return;
  CefRefPtr<CefValue> parsed = CefParseJSON(text, JSON_PARSER_RFC);
  if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) return;
  CefRefPtr<CefDictionaryValue> root = parsed->GetDictionary();
  if (!root) return;
  CefRefPtr<CefDictionaryValue> l = root->GetDictionary("local");
  if (l) rt->storage_local = l->Copy(false);
  CefRefPtr<CefDictionaryValue> sy = root->GetDictionary("sync");
  if (sy) rt->storage_sync = sy->Copy(false);
}

static void extension_save_storage(ExtensionRuntime* rt) {
  if (rt->in_private || rt->storage_file.empty()) return;
  std::string json = "{\"local\":" + extension_dict_json(rt->storage_local) +
                     ",\"sync\":" + extension_dict_json(rt->storage_sync) + "}";
  FILE* f = fopen(rt->storage_file.c_str(), "wb");
  if (!f) return;
  fwrite(json.data(), 1, json.size(), f);
  fclose(f);
}

static void extension_save_permissions(ExtensionRuntime* rt) {
  if (!rt || rt->in_private || rt->permissions_file.empty()) return;
  std::string perms = "[";
  bool first = true;
  for (const auto& p : rt->permissions) {
    if (!rt->optional_permissions.count(p)) continue;
    if (!first) perms += ",";
    first = false;
    perms += json_quote(p);
  }
  perms += "]";
  std::string origins = "[";
  first = true;
  for (const auto& o : rt->host_permissions) {
    bool optional = false;
    for (const auto& op : rt->optional_host_permissions)
      if (op == o) { optional = true; break; }
    if (!optional) continue;
    if (!first) origins += ",";
    first = false;
    origins += json_quote(o);
  }
  origins += "]";
  std::string json = "{\"permissions\":" + perms + ",\"origins\":" + origins + "}";
  FILE* f = fopen(rt->permissions_file.c_str(), "wb");
  if (!f) return;
  fwrite(json.data(), 1, json.size(), f);
  fclose(f);
  hlog("permissions_persist_saved ext=%s json=%s", rt->id.c_str(), json.c_str());
}

static void extension_load_permissions(ExtensionRuntime* rt) {
  if (!rt || rt->in_private) return;
  std::string dir = g_profile_root + "/" + safe_profile_dir(rt->profile_name) + "/Extensions";
  make_dirs(dir);
  rt->permissions_file = dir + "/" + rt->id + ".permissions.json";
  std::string text = read_text_file(rt->permissions_file);
  if (text.empty()) return;
  CefRefPtr<CefValue> parsed = CefParseJSON(text, JSON_PARSER_RFC);
  if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) return;
  CefRefPtr<CefDictionaryValue> root = parsed->GetDictionary();
  if (!root) return;
  auto load_list = [&](const char* key, std::vector<std::string>* out) {
    if (!root->HasKey(key)) return;
    CefRefPtr<CefValue> lv = root->GetValue(key);
    if (!lv || lv->GetType() != VTYPE_LIST) return;
    CefRefPtr<CefListValue> list = lv->GetList();
    if (!list) return;
    for (size_t i = 0; i < list->GetSize(); i++) {
      CefRefPtr<CefValue> iv = list->GetValue(i);
      if (iv && iv->GetType() == VTYPE_STRING) out->push_back(iv->GetString().ToString());
    }
  };
  std::vector<std::string> perms, origins;
  load_list("permissions", &perms);
  load_list("origins", &origins);
  for (const auto& p : perms)
    if (rt->optional_permissions.count(p)) rt->permissions.insert(p);
  for (const auto& o : origins) {
    bool declared = false;
    for (const auto& op : rt->optional_host_permissions)
      if (op == o) { declared = true; break; }
    if (!declared) continue;
    bool present = false;
    for (const auto& existing : rt->host_permissions)
      if (existing == o) { present = true; break; }
    if (!present) rt->host_permissions.push_back(o);
  }
  hlog("permissions_persist_loaded ext=%s perms=%zu origins=%zu", rt->id.c_str(),
       perms.size(), origins.size());
}

static void dnr_read_string_list(CefRefPtr<CefDictionaryValue> dict, const char* key,
                                 std::vector<std::string>* out) {
  if (!dict || !out || !dict->HasKey(key)) return;
  CefRefPtr<CefValue> v = dict->GetValue(key);
  if (!v) return;
  if (v->GetType() == VTYPE_STRING) {
    out->push_back(v->GetString().ToString());
  } else if (v->GetType() == VTYPE_LIST) {
    CefRefPtr<CefListValue> list = v->GetList();
    if (list) for (size_t i = 0; i < list->GetSize(); i++) {
      CefRefPtr<CefValue> item = list->GetValue(i);
      if (item && item->GetType() == VTYPE_STRING) out->push_back(item->GetString().ToString());
    }
  }
}

static bool dnr_parse_rule(CefRefPtr<CefValue> rule_value, DnrRule* out) {
  if (!rule_value || rule_value->GetType() != VTYPE_DICTIONARY || !out) return false;
  CefRefPtr<CefDictionaryValue> rule = rule_value->GetDictionary();
  if (!rule) return false;
  DnrRule r;
  r.raw_json = CefWriteJSON(rule_value, JSON_WRITER_DEFAULT).ToString();
  r.id = rule->GetInt("id");
  r.priority = rule->HasKey("priority") ? rule->GetInt("priority") : 1;
  if (rule->HasKey("action")) {
    CefRefPtr<CefValue> av = rule->GetValue("action");
    if (av && av->GetType() == VTYPE_DICTIONARY) {
      CefRefPtr<CefDictionaryValue> action = av->GetDictionary();
      if (action) {
        r.action = action->GetString("type").ToString();
        if (action->HasKey("redirect")) {
          CefRefPtr<CefValue> rv = action->GetValue("redirect");
          if (rv && rv->GetType() == VTYPE_DICTIONARY) {
            CefRefPtr<CefDictionaryValue> redirect = rv->GetDictionary();
            if (redirect) {
              r.redirect_url = redirect->GetString("url").ToString();
              r.redirect_extension_path = redirect->GetString("extensionPath").ToString();
              r.redirect_regex_substitution = redirect->GetString("regexSubstitution").ToString();
            }
          }
        }
        auto parse_header_ops = [&](const char* key, std::vector<DnrHeaderOp>* out) {
          if (!action->HasKey(key)) return;
          CefRefPtr<CefValue> hv = action->GetValue(key);
          if (!hv || hv->GetType() != VTYPE_LIST) return;
          CefRefPtr<CefListValue> hl = hv->GetList();
          if (!hl) return;
          for (size_t i = 0; i < hl->GetSize(); i++) {
            CefRefPtr<CefValue> iv = hl->GetValue(i);
            if (!iv || iv->GetType() != VTYPE_DICTIONARY) continue;
            CefRefPtr<CefDictionaryValue> h = iv->GetDictionary();
            if (!h) continue;
            DnrHeaderOp op;
            op.name = h->GetString("header").ToString();
            op.operation = h->GetString("operation").ToString();
            op.value = h->GetString("value").ToString();
            if (!op.name.empty()) out->push_back(op);
          }
        };
        parse_header_ops("requestHeaders", &r.request_headers);
        parse_header_ops("responseHeaders", &r.response_headers);
      }
    }
  }
  if (rule->HasKey("condition")) {
    CefRefPtr<CefValue> cv = rule->GetValue("condition");
    if (cv && cv->GetType() == VTYPE_DICTIONARY) {
      CefRefPtr<CefDictionaryValue> cond = cv->GetDictionary();
      if (cond) {
        r.url_filter = cond->GetString("urlFilter").ToString();
        r.regex_filter = cond->GetString("regexFilter").ToString();
        if (!r.regex_filter.empty()) r.is_regex = true;
        if (cond->HasKey("isUrlFilterCaseSensitive"))
          r.case_sensitive = cond->GetBool("isUrlFilterCaseSensitive");
        dnr_read_string_list(cond, "resourceTypes", &r.resource_types);
        dnr_read_string_list(cond, "excludedResourceTypes", &r.excluded_resource_types);
        dnr_read_string_list(cond, "requestMethods", &r.request_methods);
        dnr_read_string_list(cond, "excludedRequestMethods", &r.excluded_request_methods);
        dnr_read_string_list(cond, "requestDomains", &r.request_domains);
        dnr_read_string_list(cond, "excludedRequestDomains", &r.excluded_request_domains);
        dnr_read_string_list(cond, "initiatorDomains", &r.initiator_domains);
        dnr_read_string_list(cond, "excludedInitiatorDomains", &r.excluded_initiator_domains);
        std::string legacy_domain = cond->GetString("domain").ToString();
        if (!legacy_domain.empty()) r.request_domains.push_back(legacy_domain);
      }
    }
  }
  if (r.id <= 0 || r.action.empty()) return false;
  *out = std::move(r);
  return true;
}

static std::vector<DnrRule> dnr_parse_rules(CefRefPtr<CefValue> rules_value) {
  std::vector<DnrRule> rules;
  if (!rules_value || rules_value->GetType() != VTYPE_LIST) return rules;
  CefRefPtr<CefListValue> list = rules_value->GetList();
  if (!list) return rules;
  for (size_t i = 0; i < list->GetSize(); i++) {
    DnrRule r;
    if (dnr_parse_rule(list->GetValue(i), &r)) rules.push_back(std::move(r));
  }
  return rules;
}

static std::string dnr_rules_json(const std::vector<DnrRule>& rules) {
  std::string out = "[";
  for (size_t i = 0; i < rules.size(); i++) {
    if (i) out += ",";
    out += rules[i].raw_json.empty() ? "{}" : rules[i].raw_json;
  }
  out += "]";
  return out;
}

static void extension_save_dnr(ExtensionRuntime* rt) {
  if (!rt || rt->in_private || rt->dnr_file.empty()) return;
  std::string json = dnr_rules_json(rt->dnr_dynamic);
  FILE* f = fopen(rt->dnr_file.c_str(), "wb");
  if (!f) return;
  fwrite(json.data(), 1, json.size(), f);
  fclose(f);
}

static void extension_load_dnr(ExtensionRuntime* rt) {
  if (!rt) return;
  if (!rt->in_private) {
    std::string dir = g_profile_root + "/" + safe_profile_dir(rt->profile_name) + "/Extensions";
    make_dirs(dir);
    rt->dnr_file = dir + "/" + rt->id + ".dnr.json";
    std::string text = read_text_file(rt->dnr_file);
    if (!text.empty()) {
      CefRefPtr<CefValue> parsed = CefParseJSON(text, JSON_PARSER_RFC);
      if (parsed && parsed->GetType() == VTYPE_LIST) rt->dnr_dynamic = dnr_parse_rules(parsed);
    }
  }
  if (!rt->manifest) return;
  CefRefPtr<CefDictionaryValue> dnr = rt->manifest->GetDictionary("declarative_net_request");
  if (!dnr) return;
  CefRefPtr<CefListValue> resources = dnr->GetList("rule_resources");
  if (!resources) return;
  for (size_t i = 0; i < resources->GetSize(); i++) {
    CefRefPtr<CefDictionaryValue> entry = resources->GetDictionary(i);
    if (!entry) continue;
    ExtensionRuntime::DnrRuleset set;
    set.id = entry->GetString("id").ToString();
    set.path = entry->GetString("path").ToString();
    set.enabled = entry->HasKey("enabled") ? entry->GetBool("enabled") : true;
    if (set.id.empty() || set.path.empty() || set.path.find("..") != std::string::npos) continue;
    std::string text = read_text_file(rt->path + "/" + set.path);
    if (!text.empty()) {
      CefRefPtr<CefValue> parsed = CefParseJSON(text, JSON_PARSER_RFC);
      if (parsed) set.rules = dnr_parse_rules(parsed);
    }
    rt->dnr_static.push_back(std::move(set));
  }
}

static CefRefPtr<CefDictionaryValue> extension_storage_area(ExtensionRuntime* rt, const std::string& area) {
  if (area == "sync") return rt->storage_sync;
  if (area == "session") return rt->storage_session;
  return rt->storage_local;
}

static std::string extension_url_origin(const std::string& url) {
  size_t scheme = url.find("://");
  if (scheme == std::string::npos) return "";
  size_t end = url.find('/', scheme + 3);
  if (end == std::string::npos) return url;
  return url.substr(0, end);
}

static std::vector<std::pair<uint32_t, CefRefPtr<CefFrame>>> extension_view_frames(View* v) {
  std::vector<std::pair<uint32_t, CefRefPtr<CefFrame>>> out;
  if (!v || !v->browser) return out;
  std::set<CefFrame*> seen;
  CefRefPtr<CefFrame> main = v->browser->GetMainFrame();
  if (main) { out.push_back({0, main}); seen.insert(main.get()); }
  for (const auto& kv : v->frame_refs) {
    if (kv.second && seen.insert(kv.second.get()).second) out.push_back({kv.first, kv.second});
  }
  for (const auto& kv : v->frame_identifiers) {
    if (!kv.second.empty()) {
      CefRefPtr<CefFrame> frame = v->browser->GetFrameByIdentifier(CefString(kv.second));
      if (frame && seen.insert(frame.get()).second) out.push_back({kv.first, frame});
    }
  }
  return out;
}

static void extension_eval_background(const std::string& key, const std::string& js) {
  auto it = extension_runtimes.find(key);
  if (it == extension_runtimes.end() || !it->second->background_browser) return;
  CefRefPtr<CefFrame> frame = it->second->background_browser->GetMainFrame();
  if (frame) frame->ExecuteJavaScript(js, "", 0);
}

static void extension_eval_target(bool background, const std::string& key,
                                  uint32_t view_id, uint32_t frame_id, const std::string& js) {
  if (background) extension_eval_background(key, js);
  else {
    auto it = views.find(view_id);
    if (it != views.end()) extension_run_in_frame(it->second, frame_id, extension_id_of_key(key), js);
  }
}

static void extension_prepare_background(ExtensionRuntime* rt) {
  if (rt->background_prepared) return;
  rt->background_prepared = true;
  rt->background_has_scripts = false;
  rt->background_html_path.clear();
  rt->background_url.clear();
  if (!rt->manifest) return;
  CefRefPtr<CefDictionaryValue> bg = rt->manifest->GetDictionary("background");
  if (!bg) return;
  std::string base_url = "chrome-extension://" + rt->id + "/";
  std::string resource_base = "wv2-extension://" + rt->id + "/";
  std::string bridge =
    "<script>" + extension_script_safe(extension_runtime_js()) + "\n"
    "window.__wv2_ext_install(function(payload){ if (window.__wv2_bg_binding) window.__wv2_bg_binding(JSON.stringify(payload)); });\n"
    "window.chrome = window.__wv2_ext_init(" + json_quote(rt->id) + "," + json_quote(base_url) + "," +
    json_quote(rt->manifest_json) + "," + json_quote(extension_permissions_state_json(rt)) + ");\n</script>";
  std::string head = "<!doctype html><html><head><meta charset=\"utf-8\"><base href=\"" + resource_base + "\">" + bridge;
  std::string body;
  bool has = false;
  std::string page = bg->GetString("page").ToString();
  std::string sw = bg->GetString("service_worker").ToString();
  CefRefPtr<CefListValue> scripts = bg->GetList("scripts");
  if (!page.empty()) {
    std::string page_src = read_text_file(rt->path + "/" + page);
    if (page_src.empty()) return;
    std::string inject = "<base href=\"" + resource_base + "\">" + bridge;
    size_t headpos = extension_find_ci(page_src, "<head");
    size_t at = 0;
    if (headpos != std::string::npos) {
      size_t gt = page_src.find('>', headpos);
      if (gt != std::string::npos) at = gt + 1;
    }
    page_src.insert(at, inject);
    head = page_src;
    has = true;
  } else if (!sw.empty()) {
    std::string source = read_text_file(rt->path + "/" + sw);
    if (source.empty()) return;
    std::string type = bg->GetString("type").ToString();
    body += "<script" + std::string(type == "module" ? " type=\"module\"" : "") + ">" +
            extension_script_safe(source) + "</script>\n";
    has = true;
  } else if (scripts) {
    for (size_t i = 0; i < scripts->GetSize(); i++) {
      std::string file = scripts->GetString(i).ToString();
      if (file.empty()) continue;
      std::string source = read_text_file(rt->path + "/" + file);
      if (source.empty()) continue;
      body += "<script>" + extension_script_safe(source) + "</script>\n";
      has = true;
    }
  }
  if (!has) return;
  std::string html = page.empty() ? (head + body + "</head><body></body></html>") : head;
  std::string dir = g_profile_root + "/" +
                    std::string(rt->in_private ? "Private-" : "") + safe_profile_dir(rt->profile_name) + "/Extensions";
  make_dirs(dir);
  std::string path = dir + "/wv2-bg-" + rt->id + ".html";
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) return;
  fwrite(html.data(), 1, html.size(), f);
  fclose(f);
  rt->background_html_path = path;
  rt->background_url = "file://" + url_encode_path(path);
  rt->background_has_scripts = true;
}

static Window extension_hidden_parent = 0;
static Window extension_ensure_hidden_parent() {
  if (!extension_hidden_parent && watch_display) {
    extension_hidden_parent = XCreateSimpleWindow(watch_display, DefaultRootWindow(watch_display),
                                                  0, 0, 1, 1, 0, 0, 0);
    XFlush(watch_display);
  }
  return extension_hidden_parent;
}

static void extension_handle_background_payload(const std::string& runtime_key, const std::string& payload);
static void extension_webrequest_block_decision(CefRefPtr<CefDictionaryValue> d);
static void extension_handle_response(CefRefPtr<CefDictionaryValue> d);
static void extension_storage_request(bool from_background, const std::string& runtime_key,
                                      uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d);
static void extension_resolve_context(bool from_background, const std::string& runtime_key,
                                      uint32_t view_id, uint32_t frame_id,
                                      uint32_t req, bool has, const std::string& value_json);
static void extension_tabs_query(bool from_background, const std::string& runtime_key,
                                 uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d);
static std::string extension_tab_json(ExtensionRuntime* rt, View* tv, int index, bool active, const std::string& override_url = "");
static std::string extension_virtual_tab_json(const ExtensionVirtualTab& tab, int index, bool active, bool sensitive = true);
static std::string extension_virtual_window_json(const ExtensionVirtualWindow& win, bool populate);
static uint32_t extension_create_hidden_tab_view(ExtensionRuntime* rt, uint32_t tab_id, int window_id,
                                                 bool active, const std::string& url);
static void extension_close_hidden_tab_view(uint32_t tab_id);
static uint32_t extension_first_primary_view_id(ExtensionRuntime* rt);
static void extension_tabs_send(bool from_background, const std::string& runtime_key,
                                uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d);
static void extension_handle_connect(bool from_background, const std::string& runtime_key,
                                     uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d);
static void extension_handle_port_post(bool from_background, const std::string& runtime_key,
                                       uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d);
static void extension_handle_port_disconnect(bool from_background, const std::string& runtime_key,
                                             uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d);
static void extension_handle_port_ready(bool from_background, const std::string& runtime_key,
                                        uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d);
static void extension_tabs_op(bool from_background, const std::string& runtime_key,
                              uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d);
static void extension_runtime_op(bool from_background, const std::string& runtime_key,
                                 uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d);
static void extension_exec_script(bool from_background, const std::string& runtime_key,
                                  uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d);
static void extension_dnr_op(bool from_background, const std::string& runtime_key,
                             uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d);
static void dnr_clear_allow_all();
static void extension_alarms_op(bool from_background, const std::string& runtime_key,
                                uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d);
static void extension_notifications_op(bool from_background, const std::string& runtime_key,
                                       uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d);
static void extension_context_menus_op(bool from_background, const std::string& runtime_key,
                                       uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d);
static void extension_permissions_op(bool from_background, const std::string& runtime_key,
                                     uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d);
static void extension_action_op(bool from_background, const std::string& runtime_key,
                                uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d);
static CefRefPtr<CefResourceHandler> create_extension_resource_handler(const std::string& url);

class ExtensionUrlRequestHandler : public CefResourceRequestHandler {
 public:
  ExtensionUrlRequestHandler(std::string url, std::string initiator = "", std::string document_url = "",
                             bool is_main_frame = false, bool privileged = false)
      : url_(std::move(url)) {
    allowed_ = extension_resource_access_allowed(url_, initiator, document_url, is_main_frame, privileged);
  }
  ReturnValue OnBeforeResourceLoad(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest>,
                                   CefRefPtr<CefCallback>) override {
    return allowed_ ? RV_CONTINUE : RV_CANCEL;
  }
  CefRefPtr<CefResourceHandler> GetResourceHandler(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                                   CefRefPtr<CefRequest>) override {
    return allowed_ ? create_extension_resource_handler(url_) : nullptr;
  }
 private:
  std::string url_;
  bool allowed_ = false;
  IMPLEMENT_REFCOUNTING(ExtensionUrlRequestHandler);
};

class BackgroundClient : public CefClient,
                         public CefLifeSpanHandler,
                         public CefLoadHandler,
                         public CefDevToolsMessageObserver,
                         public CefRequestHandler {
 public:
  BackgroundClient(const std::string& key, uint64_t generation)
      : key_(key), generation_(generation) {}
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }
  CefRefPtr<CefResourceRequestHandler> GetResourceRequestHandler(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                                                 CefRefPtr<CefRequest> request, bool, bool,
                                                                 const CefString&, bool&) override {
    std::string url = request ? request->GetURL().ToString() : "";
    if (url.rfind("chrome-extension://", 0) == 0 || url.rfind("wv2-extension://", 0) == 0)
      return new ExtensionUrlRequestHandler(url, "", "", false, true);
    return nullptr;
  }
  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    auto it = extension_runtimes.find(key_);
    if (it == extension_runtimes.end() || it->second->background_generation != generation_) {
      browser->GetHost()->CloseBrowser(true);
      return;
    }
    ExtensionRuntime* rt = it->second.get();
    rt->background_browser = browser;
    registration_ = browser->GetHost()->AddDevToolsMessageObserver(this);
    CefRefPtr<CefBrowserHost> host = browser->GetHost();
    host->ExecuteDevToolsMethod(0, "Page.enable", nullptr);
    host->ExecuteDevToolsMethod(0, "Runtime.enable", nullptr);
    CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
    p->SetString("name", "__wv2_bg_binding");
    host->ExecuteDevToolsMethod(0, "Runtime.addBinding", p);
    hlog("extension_background_created key=%s url=%s", key_.c_str(), rt->background_url.c_str());
  }
  void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
    auto it = extension_runtimes.find(key_);
    if (it != extension_runtimes.end() && it->second->background_generation == generation_) {
      if (it->second->background_browser == browser) {
        it->second->background_browser = nullptr;
        it->second->background_ready = false;
        it->second->background_client = nullptr;
      }
    }
    registration_ = nullptr;
  }
  void OnLoadEnd(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int) override {
    if (!frame || !frame->IsMain()) return;
    auto it = extension_runtimes.find(key_);
    if (it == extension_runtimes.end() || it->second->background_generation != generation_) return;
    ExtensionRuntime* rt = it->second.get();
    if (!loaded_url_) {
      loaded_url_ = true;
      hlog("extension_background_navigate key=%s url=%s", key_.c_str(), rt->background_url.c_str());
      frame->LoadURL(rt->background_url);
      return;
    }
    rt->background_ready = true;
    hlog("extension_background_ready key=%s pending=%zu", key_.c_str(), rt->pending_background.size());
    auto pending = std::move(rt->pending_background);
    rt->pending_background.clear();
    CefRefPtr<CefFrame> main = browser->GetMainFrame();
    if (!main) return;
    for (const auto& pd : pending) {
      main->ExecuteJavaScript(
          "window.__wv2_ext_dispatch && window.__wv2_ext_dispatch(" + json_quote(rt->id) + "," +
          json_quote(pd.dispatch_id) + "," + json_quote(pd.msg_json) + "," + json_quote(pd.sender_json) + ");",
          "", 0);
    }
    main->ExecuteJavaScript("window.__wv2_ext_fire_installed && window.__wv2_ext_fire_installed(" +
                            json_quote(rt->id) + ");", "", 0);
  }
  void OnDevToolsEvent(CefRefPtr<CefBrowser>, const CefString& method, const void* params, size_t size) override {
    CEF_REQUIRE_UI_THREAD();
    std::lock_guard<std::recursive_mutex> state(state_lock);
    std::string m = method.ToString();
    std::string text(static_cast<const char*>(params), size);
    if (m == "Runtime.bindingCalled") {
      CefRefPtr<CefValue> parsed = CefParseJSON(text, JSON_PARSER_RFC);
      if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) return;
      CefRefPtr<CefDictionaryValue> p = parsed->GetDictionary();
      if (!p || p->GetString("name") != "__wv2_bg_binding") return;
      extension_handle_background_payload(key_, p->GetString("payload").ToString());
    } else if (m == "Runtime.exceptionThrown") {
      hlog("extension_background_exception key=%s params=%.600s", key_.c_str(), text.c_str());
    } else if (m == "Runtime.consoleAPICalled") {
      hlog("extension_background_console key=%s params=%.400s", key_.c_str(), text.c_str());
    }
  }
 private:
  std::string key_;
  uint64_t generation_ = 0;
  bool loaded_url_ = false;
  CefRefPtr<CefRegistration> registration_;
  IMPLEMENT_REFCOUNTING(BackgroundClient);
};

static void extension_start_background(ExtensionRuntime* rt) {
  if (!rt || rt->background_client || rt->enabled_views.empty()) return;
  extension_prepare_background(rt);
  if (!rt->background_has_scripts || rt->background_url.empty()) return;
  if (!extension_ensure_hidden_parent()) return;
  uint64_t generation = ++rt->background_generation;
  rt->background_ready = false;
  CefWindowInfo info;
  info.SetAsChild(extension_hidden_parent, CefRect(0, 0, 1, 1));
  CefBrowserSettings settings;
  CefRefPtr<BackgroundClient> client = new BackgroundClient(rt->key, generation);
  rt->background_client = client;
  hlog("extension_background_start key=%s id=%s url=%s", rt->key.c_str(), rt->id.c_str(),
       rt->background_url.c_str());
  CefBrowserHost::CreateBrowser(info, client, "about:blank", settings, nullptr, rt->request_context);
}

static void extension_cancel_pending_runtime(const std::string& key);

static void extension_stop_background(ExtensionRuntime* rt) {
  if (!rt) return;
  rt->background_generation++;
  rt->background_ready = false;
  CefRefPtr<CefBrowser> browser = rt->background_browser;
  rt->background_browser = nullptr;
  rt->background_client = nullptr;
  if (browser) browser->GetHost()->CloseBrowser(true);
  extension_cancel_pending_runtime(rt->key);
  rt->pending_background.clear();
}

static void extension_resolve_source(const std::shared_ptr<struct ExtPendingResponse>& p,
                                     bool has, const std::string& value_json);

struct ExtPendingResponse {
  bool source_background = false;
  std::string runtime_key;
  std::string ext_id;
  uint32_t source_view = 0, source_frame = 0, source_req = 0;
  int remaining = 1;
  bool resolved = false;
  std::vector<std::string> dispatch_ids;
};
static std::map<std::string, std::shared_ptr<ExtPendingResponse>> extension_pending;
static uint64_t next_extension_dispatch = 1;

static void extension_resolve_source(const std::shared_ptr<ExtPendingResponse>& p,
                                     bool has, const std::string& value_json) {
  if (!p || p->resolved) return;
  p->resolved = true;
  for (const auto& id : p->dispatch_ids) {
    if (!id.empty()) extension_pending.erase(id);
  }
  std::string js = "window.__wv2_ext_resolve && window.__wv2_ext_resolve(" +
                   std::to_string(p->source_req) + "," + (has ? "1" : "0") + "," +
                   json_quote(value_json) + ");";
  extension_eval_target(p->source_background, p->runtime_key, p->source_view, p->source_frame, js);
}

static void extension_cancel_pending_runtime(const std::string& key) {
  std::vector<std::shared_ptr<ExtPendingResponse>> pending;
  for (auto it = extension_pending.begin(); it != extension_pending.end();) {
    if (it->second && it->second->runtime_key == key) {
      pending.push_back(it->second);
      it = extension_pending.erase(it);
    } else {
      ++it;
    }
  }
  for (const auto& p : pending) {
    if (p && !p->resolved) extension_resolve_source(p, false, "undefined");
  }
}

static void extension_message_timeout(std::shared_ptr<ExtPendingResponse> p) {
  if (p && !p->resolved) extension_resolve_source(p, false, "undefined");
}

struct ExtTarget { uint32_t view = 0, frame = 0; };

static void extension_dispatch_to_targets(const std::shared_ptr<ExtPendingResponse>& pending,
                                          const std::string& ext_id,
                                          const std::vector<ExtTarget>& targets,
                                          const std::string& msg_json,
                                          const std::string& sender_json) {
  if (!pending) return;
  if (targets.empty()) {
    extension_resolve_source(pending, false, "undefined");
    return;
  }
  pending->remaining = static_cast<int>(targets.size());
  for (const auto& t : targets) {
    std::string dispatch_id = std::to_string(next_extension_dispatch++);
    pending->dispatch_ids.push_back(dispatch_id);
    extension_pending[dispatch_id] = pending;
    std::string js = "window.__wv2_ext_dispatch && window.__wv2_ext_dispatch(" +
                     json_quote(ext_id) + "," + json_quote(dispatch_id) + "," +
                     json_quote(msg_json) + "," + json_quote(sender_json) + ");";
    {
      auto vit = views.find(t.view);
      if (vit != views.end()) extension_run_in_frame(vit->second, t.frame, ext_id, js);
    }
  }
  CefPostDelayedTask(TID_UI, base::BindOnce(&extension_message_timeout, pending), 3000);
}

static std::string extension_content_sender_json(View* v, uint32_t frame_id, const std::string& ext_id) {
  CefRefPtr<CefFrame> frame = view_frame(v, frame_id);
  std::string url = frame ? unmap_file_url(frame->GetURL().ToString()) : "";
  CefRefPtr<CefDictionaryValue> sender = CefDictionaryValue::Create();
  sender->SetString("id", ext_id);
  sender->SetString("url", url);
  sender->SetString("origin", extension_url_origin(url));
  CefRefPtr<CefDictionaryValue> tab = CefDictionaryValue::Create();
  tab->SetInt("id", v ? static_cast<int>(v->id) : 0);
  tab->SetString("url", url);
  sender->SetValue("tab", extension_value_for_dict(tab));
  sender->SetInt("frameId", static_cast<int>(frame_id));
  return CefWriteJSON(extension_value_for_dict(sender), JSON_WRITER_DEFAULT).ToString();
}

static std::string extension_background_sender_json(ExtensionRuntime* rt) {
  CefRefPtr<CefDictionaryValue> sender = CefDictionaryValue::Create();
  sender->SetString("id", rt ? rt->id : "");
  sender->SetString("url", rt ? rt->background_url : "");
  sender->SetString("origin", rt ? extension_url_origin(rt->background_url) : "");
  return CefWriteJSON(extension_value_for_dict(sender), JSON_WRITER_DEFAULT).ToString();
}

static void extension_fail_target(bool background, const std::string& key,
                                  uint32_t view_id, uint32_t frame_id, uint32_t req) {
  std::string js = "window.__wv2_ext_resolve && window.__wv2_ext_resolve(" +
                   std::to_string(req) + ",0,\"undefined\");";
  extension_eval_target(background, key, view_id, frame_id, js);
}

static void extension_handle_response(CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  std::string reply_to = d->GetString("replyTo").ToString();
  auto it = extension_pending.find(reply_to);
  if (it == extension_pending.end()) return;
  auto p = it->second;
  extension_pending.erase(it);
  if (p->resolved) return;
  bool has = d->GetBool("has");
  std::string value_json = "undefined";
  if (has && d->HasKey("value")) {
    CefRefPtr<CefValue> v = d->GetValue("value");
    if (v) value_json = CefWriteJSON(v, JSON_WRITER_DEFAULT).ToString();
  }
  if (has) {
    extension_resolve_source(p, true, value_json);
  } else {
    p->remaining--;
    if (p->remaining <= 0) extension_resolve_source(p, false, "undefined");
  }
}

static void extension_deliver_to_background(ExtensionRuntime* rt, const std::string& dispatch_id,
                                            const std::string& msg_json, const std::string& sender_json) {
  if (rt->background_ready) {
    extension_eval_background(rt->key,
        "window.__wv2_ext_dispatch && window.__wv2_ext_dispatch(" + json_quote(rt->id) + "," +
        json_quote(dispatch_id) + "," + json_quote(msg_json) + "," + json_quote(sender_json) + ");");
  } else {
    rt->pending_background.push_back({dispatch_id, msg_json, sender_json});
  }
}

static void extension_send_from_view(View* v, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!v || !d) return;
  std::string ext_id = d->GetString("ext").ToString();
  uint32_t req = static_cast<uint32_t>(d->GetInt("req"));
  std::string key = extension_runtime_key(v, ext_id);
  auto it = extension_runtimes.find(key);
  if (it == extension_runtimes.end() || !it->second->enabled_views.count(v->id)) {
    extension_fail_target(false, key, v->id, frame_id, req);
    return;
  }
  ExtensionRuntime* rt = it->second.get();
  std::string msg_json = d->HasKey("msg") ? CefWriteJSON(d->GetValue("msg"), JSON_WRITER_DEFAULT).ToString() : "null";
  CefRefPtr<CefFrame> frame = view_frame(v, frame_id);
  std::string url = frame ? frame->GetURL().ToString() : "";
  CefRefPtr<CefDictionaryValue> sender = CefDictionaryValue::Create();
  sender->SetString("id", ext_id);
  sender->SetString("url", url);
  sender->SetString("origin", extension_url_origin(url));
  CefRefPtr<CefDictionaryValue> tab = CefDictionaryValue::Create();
  tab->SetInt("id", static_cast<int>(v->id));
  tab->SetString("url", url);
  sender->SetValue("tab", extension_value_for_dict(tab));
  sender->SetInt("frameId", static_cast<int>(frame_id));
  std::string sender_json = CefWriteJSON(extension_value_for_dict(sender), JSON_WRITER_DEFAULT).ToString();
  if (!rt->background_client) extension_start_background(rt);
  if (!rt->background_client) {
    extension_fail_target(false, key, v->id, frame_id, req);
    return;
  }
  std::string dispatch_id = std::to_string(next_extension_dispatch++);
  auto pending = std::make_shared<ExtPendingResponse>();
  pending->source_background = false;
  pending->runtime_key = key;
  pending->ext_id = ext_id;
  pending->source_view = v->id;
  pending->source_frame = frame_id;
  pending->source_req = req;
  pending->remaining = 1;
  pending->dispatch_ids.push_back(dispatch_id);
  extension_pending[dispatch_id] = pending;
  extension_deliver_to_background(rt, dispatch_id, msg_json, sender_json);
}

static void extension_send_from_background(const std::string& key, CefRefPtr<CefDictionaryValue> d) {
  auto it = extension_runtimes.find(key);
  if (it == extension_runtimes.end() || !d) return;
  ExtensionRuntime* rt = it->second.get();
  uint32_t req = static_cast<uint32_t>(d->GetInt("req"));
  std::string ext_id = rt->id;
  std::string msg_json = d->HasKey("msg") ? CefWriteJSON(d->GetValue("msg"), JSON_WRITER_DEFAULT).ToString() : "null";
  CefRefPtr<CefDictionaryValue> sender = CefDictionaryValue::Create();
  sender->SetString("id", ext_id);
  sender->SetString("url", rt->background_url);
  sender->SetString("origin", extension_url_origin(rt->background_url));
  std::string sender_json = extension_background_sender_json(rt);
  std::vector<ExtTarget> targets;
  for (uint32_t vid : rt->enabled_views) {
    auto vit = views.find(vid);
    if (vit == views.end() || !vit->second) continue;
    for (const auto& fr : extension_view_frames(vit->second)) targets.push_back({vid, fr.first});
  }
  auto pending = std::make_shared<ExtPendingResponse>();
  pending->source_background = true;
  pending->runtime_key = key;
  pending->ext_id = ext_id;
  pending->source_req = req;
  extension_dispatch_to_targets(pending, ext_id, targets, msg_json, sender_json);
}

struct ExtensionContext {
  bool background = false;
  std::string runtime_key;
  uint32_t view = 0, frame = 0;
};

struct ExtensionPort {
  std::string id, runtime_key, ext_id, name;
  ExtensionContext sender, receiver;
  bool open = true;
  bool sender_ready = false, receiver_ready = false;
  std::deque<std::string> to_sender, to_receiver;
};

static std::map<std::string, ExtensionPort> extension_ports;
static uint64_t next_extension_port_id = 1;

static bool extension_context_is(const ExtensionContext& c, bool from_background,
                                 const std::string& key, uint32_t view_id, uint32_t frame_id) {
  if (c.background != from_background) return false;
  if (from_background) return c.runtime_key == key;
  return c.view == view_id && c.frame == frame_id;
}

static void extension_eval_context(const ExtensionContext& ctx, const std::string& js) {
  extension_eval_target(ctx.background, ctx.runtime_key, ctx.view, ctx.frame, js);
}

static void extension_resolve_context(bool from_background, const std::string& key,
                                      uint32_t view_id, uint32_t frame_id,
                                      uint32_t req, bool has, const std::string& value_json) {
  std::string js = "window.__wv2_ext_resolve && window.__wv2_ext_resolve(" +
                   std::to_string(req) + "," + (has ? "1" : "0") + "," +
                   json_quote(value_json) + ");";
  extension_eval_target(from_background, key, view_id, frame_id, js);
}

static void extension_port_deliver_ctx(const ExtensionContext& ctx, const std::string& port_id,
                                       const std::string& msg_json) {
  std::string js = "window.__wv2_ext_port_deliver && window.__wv2_ext_port_deliver(" +
                   json_quote(port_id) + "," + json_quote(msg_json) + ");";
  extension_eval_context(ctx, js);
}

static void extension_port_disconnect_ctx(const ExtensionContext& ctx, const std::string& port_id) {
  std::string js = "window.__wv2_ext_port_disconnect && window.__wv2_ext_port_disconnect(" +
                   json_quote(port_id) + ");";
  extension_eval_context(ctx, js);
}

static void extension_handle_connect(bool from_background, const std::string& runtime_key,
                                     uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  uint32_t req = static_cast<uint32_t>(d->GetInt("req"));
  std::string ext_id = d->GetString("ext").ToString();
  std::string name = d->GetString("name").ToString();
  std::string kind = d->GetString("kind").ToString();
  std::string key = runtime_key;
  ExtensionRuntime* rt = nullptr;
  View* ov = nullptr;
  if (from_background) {
    auto it = extension_runtimes.find(key);
    if (it != extension_runtimes.end()) rt = it->second.get();
    if (rt) ext_id = rt->id;
  } else {
    auto vit = views.find(view_id);
    if (vit != views.end() && vit->second) {
      ov = vit->second;
      key = extension_runtime_key(ov, ext_id);
      auto it = extension_runtimes.find(key);
      if (it != extension_runtimes.end()) rt = it->second.get();
    }
  }
  auto nack = [&]() {
    std::string js = "window.__wv2_ext_port_ack && window.__wv2_ext_port_ack(" +
                     std::to_string(req) + ",0,0);";
    extension_eval_target(from_background, key, view_id, frame_id, js);
  };
  if (!rt || (!from_background && (!ov || !rt->enabled_views.count(view_id)))) { nack(); return; }
  ExtensionContext sender;
  sender.background = from_background;
  sender.runtime_key = key;
  sender.view = from_background ? 0 : view_id;
  sender.frame = from_background ? 0 : frame_id;
  ExtensionContext receiver;
  receiver.runtime_key = key;
  if (kind == "tabs") {
    uint32_t tab_id = static_cast<uint32_t>(d->GetInt("tabId"));
    uint32_t want_frame = d->HasKey("frameId") ? static_cast<uint32_t>(d->GetInt("frameId")) : 0;
    auto vit = views.find(tab_id);
    if (vit == views.end() || !vit->second || !rt->enabled_views.count(tab_id)) { nack(); return; }
    if (want_frame != 0 && !view_frame(vit->second, want_frame)) { nack(); return; }
    receiver.background = false;
    receiver.view = tab_id;
    receiver.frame = want_frame;
  } else {
    if (!from_background) {
      if (!rt->background_browser || !rt->background_ready) { nack(); return; }
      receiver.background = true;
    } else {
      uint32_t target_view = extension_first_primary_view_id(rt);
      if (!target_view) { nack(); return; }
      auto vit = views.find(target_view);
      if (vit == views.end() || !vit->second) { nack(); return; }
      receiver.background = false;
      receiver.view = target_view;
      receiver.frame = 0;
    }
  }
  std::string port_id = std::to_string(next_extension_port_id++);
  ExtensionPort port;
  port.id = port_id;
  port.runtime_key = key;
  port.ext_id = ext_id;
  port.name = name;
  port.sender = sender;
  port.receiver = receiver;
  extension_ports[port_id] = port;
  std::string sender_json = from_background ? extension_background_sender_json(rt)
                                            : extension_content_sender_json(ov, frame_id, ext_id);
  std::string ack_js = "window.__wv2_ext_port_ack && window.__wv2_ext_port_ack(" +
                       std::to_string(req) + ",1," + json_quote(port_id) + ");";
  extension_eval_context(sender, ack_js);
  std::string open_js = "window.__wv2_ext_port_open && window.__wv2_ext_port_open(" +
                        json_quote(port_id) + "," + json_quote(ext_id) + "," + json_quote(name) + "," +
                        json_quote(sender_json) + ");";
  extension_eval_context(receiver, open_js);
}

static void extension_handle_port_ready(bool from_background, const std::string& runtime_key,
                                        uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  std::string port_id = d->GetString("portId").ToString();
  auto it = extension_ports.find(port_id);
  if (it == extension_ports.end() || !it->second.open) return;
  ExtensionPort& port = it->second;
  if (extension_context_is(port.sender, from_background, runtime_key, view_id, frame_id)) {
    port.sender_ready = true;
    auto pending = std::move(port.to_sender);
    port.to_sender.clear();
    for (const auto& msg : pending) extension_port_deliver_ctx(port.sender, port_id, msg);
  } else if (extension_context_is(port.receiver, from_background, runtime_key, view_id, frame_id)) {
    port.receiver_ready = true;
    auto pending = std::move(port.to_receiver);
    port.to_receiver.clear();
    for (const auto& msg : pending) extension_port_deliver_ctx(port.receiver, port_id, msg);
  }
}

static void extension_handle_port_post(bool from_background, const std::string& runtime_key,
                                       uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  std::string port_id = d->GetString("portId").ToString();
  auto it = extension_ports.find(port_id);
  if (it == extension_ports.end() || !it->second.open) return;
  ExtensionPort& port = it->second;
  std::string msg_json = d->HasKey("msg") ? CefWriteJSON(d->GetValue("msg"), JSON_WRITER_DEFAULT).ToString() : "null";
  if (extension_context_is(port.sender, from_background, runtime_key, view_id, frame_id)) {
    if (port.receiver_ready) extension_port_deliver_ctx(port.receiver, port_id, msg_json);
    else port.to_receiver.push_back(msg_json);
  } else if (extension_context_is(port.receiver, from_background, runtime_key, view_id, frame_id)) {
    if (port.sender_ready) extension_port_deliver_ctx(port.sender, port_id, msg_json);
    else port.to_sender.push_back(msg_json);
  }
}

static void extension_handle_port_disconnect(bool from_background, const std::string& runtime_key,
                                             uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  std::string port_id = d->GetString("portId").ToString();
  auto it = extension_ports.find(port_id);
  if (it == extension_ports.end()) return;
  ExtensionPort port = it->second;
  extension_ports.erase(it);
  if (!port.open) return;
  if (extension_context_is(port.sender, from_background, runtime_key, view_id, frame_id)) {
    extension_port_disconnect_ctx(port.receiver, port_id);
  } else if (extension_context_is(port.receiver, from_background, runtime_key, view_id, frame_id)) {
    extension_port_disconnect_ctx(port.sender, port_id);
  }
}

static uint32_t extension_first_primary_view_id(ExtensionRuntime* rt) {
  if (!rt) return 0;
  for (uint32_t vid : rt->enabled_views) {
    auto it = views.find(vid);
    if (it != views.end() && it->second && !it->second->hidden_extension_tab) return vid;
  }
  return 0;
}

static uint64_t extension_steady_ms() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}

static bool extension_view_recent_gesture(View* v, uint32_t frame_id, uint64_t window_ms) {
  if (!v) return false;
  uint64_t now = extension_steady_ms();
  std::lock_guard<std::mutex> lock(v->gestures_lock);
  auto it = v->frame_gestures.find(frame_id);
  if (it != v->frame_gestures.end() && now <= it->second + window_ms) return true;
  return frame_id != 0 && v->last_user_gesture > 0 && now <= v->last_user_gesture + window_ms;
}

// activeTab grants temporary host access to the active primary WebView tab only
// after a trusted user gesture in that tab; the grant lasts for the document
// URL and is re-established after navigation by a new gesture.
static bool extension_active_tab_matches(ExtensionRuntime* rt, View* tv) {
  if (!rt || !tv || tv->hidden_extension_tab) return false;
  if (!extension_has_permission(rt, "activeTab")) return false;
  if (tv->id != extension_first_primary_view_id(rt)) return false;
  std::string url;
  if (tv->browser && tv->browser->GetMainFrame())
    url = unmap_file_url(tv->browser->GetMainFrame()->GetURL().ToString());
  auto git = rt->active_tab_grants.find(tv->id);
  if (git != rt->active_tab_grants.end() && git->second == url) return true;
  if (!extension_view_recent_gesture(tv, 0, 5000)) return false;
  rt->active_tab_grants[tv->id] = url;
  hlog("active_tab_granted view=%u ext=%s url=%s", tv->id, rt->id.c_str(), url.c_str());
  return true;
}

static std::string extension_virtual_tab_actual_url(const ExtensionVirtualTab& tab, View* v) {
  if (v && v->browser) {
    CefRefPtr<CefFrame> main = v->browser->GetMainFrame();
    if (main) {
      std::string url = unmap_file_url(main->GetURL().ToString());
      if (!url.empty() && url != "about:blank") return url;
    }
  }
  return tab.url;
}

static std::string extension_virtual_tab_actual_title(const ExtensionVirtualTab& tab, View* v) {
  if (v && !v->title.empty()) return v->title;
  return tab.title;
}

static std::string extension_virtual_tab_json(const ExtensionVirtualTab& tab, int index, bool active,
                                              bool sensitive) {
  View* v = nullptr;
  auto vit = views.find(tab.id);
  if (vit != views.end()) v = vit->second;
  std::string url = extension_virtual_tab_actual_url(tab, v);
  std::string title = extension_virtual_tab_actual_title(tab, v);
  std::string out = std::string("{\"id\":") + std::to_string(tab.id) +
         ",\"index\":" + std::to_string(index) +
         ",\"windowId\":" + std::to_string(tab.window_id) +
         ",\"active\":" + (active ? "true" : "false") +
         ",\"highlighted\":" + (active ? "true" : "false") +
         ",\"pinned\":false";
  if (sensitive) out += std::string(",\"url\":") + json_quote(url) + ",\"title\":" + json_quote(title);
  out += std::string(",\"status\":\"complete\",\"incognito\":") + (tab.incognito ? "true" : "false") +
         ",\"audible\":false,\"discarded\":false}";
  return out;
}

static std::string extension_virtual_window_json(const ExtensionVirtualWindow& win, bool populate) {
  std::string tabs = "[]";
  if (populate) {
    tabs = "[";
    bool first = true;
    for (uint32_t tid : win.tab_ids) {
      auto it = extension_virtual_tabs.find(tid);
      if (it == extension_virtual_tabs.end()) continue;
      if (!first) tabs += ",";
      first = false;
      tabs += extension_virtual_tab_json(it->second, 0, it->second.active);
    }
    tabs += "]";
  }
  return std::string("{\"id\":") + std::to_string(win.id) + ",\"focused\":false,\"top\":0,\"left\":0,"
         "\"width\":800,\"height\":600,\"incognito\":" + (win.incognito ? "true" : "false") +
         ",\"type\":\"normal\",\"state\":\"normal\"" +
         (populate ? ",\"tabs\":" + tabs : "") + "}";
}

static void extension_tabs_query(bool from_background, const std::string& runtime_key,
                                 uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  uint32_t req = static_cast<uint32_t>(d->GetInt("req"));
  std::string ext_id = d->GetString("ext").ToString();
  std::string key = runtime_key;
  ExtensionRuntime* rt = nullptr;
  if (from_background) {
    auto it = extension_runtimes.find(key);
    if (it != extension_runtimes.end()) rt = it->second.get();
    if (rt) ext_id = rt->id;
  } else {
    auto vit = views.find(view_id);
    if (vit != views.end() && vit->second) {
      key = extension_runtime_key(vit->second, ext_id);
      auto it = extension_runtimes.find(key);
      if (it != extension_runtimes.end()) rt = it->second.get();
    }
  }
  if (!rt) { extension_resolve_context(from_background, key, view_id, frame_id, req, false, "undefined"); return; }
  std::string profile_key = extension_runtime_profile_key(key);
  CefRefPtr<CefDictionaryValue> query;
  if (d->HasKey("query")) {
    CefRefPtr<CefValue> qv = d->GetValue("query");
    if (qv && qv->GetType() == VTYPE_DICTIONARY) query = qv->GetDictionary();
  }
  auto url_matches = [&](const std::string& url) -> bool {
    if (!query || !query->HasKey("url")) return true;
    CefRefPtr<CefValue> uv = query->GetValue("url");
    if (!uv) return false;
    if (uv->GetType() == VTYPE_STRING)
      return wildcard_match(uv->GetString().ToString().c_str(), url.c_str());
    if (uv->GetType() == VTYPE_LIST) {
      CefRefPtr<CefListValue> ul = uv->GetList();
      if (ul) for (size_t i = 0; i < ul->GetSize(); i++) {
        CefRefPtr<CefValue> item = ul->GetValue(i);
        if (item && item->GetType() == VTYPE_STRING) {
          std::string pat = item->GetString().ToString();
          if (wildcard_match(pat.c_str(), url.c_str())) return true;
        }
      }
    }
    return false;
  };
  std::string json = "[";
  size_t out_index = 0;
  uint32_t first_view = extension_first_primary_view_id(rt);
  for (uint32_t vid : rt->enabled_views) {
    auto vit = views.find(vid);
    if (vit == views.end() || !vit->second || !vit->second->browser) continue;
    View* tv = vit->second;
    if (tv->hidden_extension_tab) continue;
    bool active = (vid == first_view);
    std::string url;
    if (tv->browser) {
      CefRefPtr<CefFrame> main = tv->browser->GetMainFrame();
      if (main) url = unmap_file_url(main->GetURL().ToString());
    }
    bool include = true;
    if (query) {
      if (query->HasKey("active") && query->GetBool("active") != active) include = false;
      if (include && !url_matches(url)) include = false;
      if (include && query->HasKey("windowId") && query->GetInt("windowId") != 1) include = false;
    }
    if (!include) continue;
    if (out_index) json += ",";
    json += extension_tab_json(rt, tv, static_cast<int>(out_index), active);
    out_index++;
  }
  for (const auto& kv : extension_virtual_tabs) {
    const ExtensionVirtualTab& vt = kv.second;
    if (vt.profile_key != profile_key) continue;
    View* vv = nullptr;
    auto vvit = views.find(vt.id);
    if (vvit != views.end()) vv = vvit->second;
    std::string actual_url = extension_virtual_tab_actual_url(vt, vv);
    bool include = true;
    if (query) {
      if (query->HasKey("active") && query->GetBool("active") != vt.active) include = false;
      if (include && !url_matches(actual_url)) include = false;
      if (include && query->HasKey("windowId") && query->GetInt("windowId") != vt.window_id) include = false;
    }
    if (!include) continue;
    if (out_index) json += ",";
    json += extension_virtual_tab_json(vt, static_cast<int>(out_index), vt.active);
    out_index++;
  }
  json += "]";
  extension_resolve_context(from_background, key, view_id, frame_id, req, true, json);
}

static void extension_tabs_send(bool from_background, const std::string& runtime_key,
                                uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  uint32_t req = static_cast<uint32_t>(d->GetInt("req"));
  std::string ext_id = d->GetString("ext").ToString();
  std::string key = runtime_key;
  ExtensionRuntime* rt = nullptr;
  View* ov = nullptr;
  if (from_background) {
    auto it = extension_runtimes.find(key);
    if (it != extension_runtimes.end()) rt = it->second.get();
    if (rt) ext_id = rt->id;
  } else {
    auto vit = views.find(view_id);
    if (vit != views.end() && vit->second) {
      ov = vit->second;
      key = extension_runtime_key(ov, ext_id);
      auto it = extension_runtimes.find(key);
      if (it != extension_runtimes.end()) rt = it->second.get();
    }
  }
  if (!rt) { extension_resolve_context(from_background, key, view_id, frame_id, req, false, "undefined"); return; }
  uint32_t tab_id = static_cast<uint32_t>(d->GetInt("tabId"));
  auto vit = views.find(tab_id);
  if (vit == views.end() || !vit->second || !rt->enabled_views.count(tab_id)) {
    extension_resolve_context(from_background, key, view_id, frame_id, req, false, "undefined");
    return;
  }
  uint32_t want_frame = d->HasKey("frameId") ? static_cast<uint32_t>(d->GetInt("frameId")) : 0;
  std::vector<ExtTarget> targets;
  if (want_frame != 0) {
    if (view_frame(vit->second, want_frame)) targets.push_back({tab_id, want_frame});
  } else {
    for (const auto& fr : extension_view_frames(vit->second)) targets.push_back({tab_id, fr.first});
  }
  std::string msg_json = d->HasKey("msg") ? CefWriteJSON(d->GetValue("msg"), JSON_WRITER_DEFAULT).ToString() : "null";
  std::string sender_json = from_background ? extension_background_sender_json(rt)
                                            : extension_content_sender_json(ov, frame_id, ext_id);
  auto pending = std::make_shared<ExtPendingResponse>();
  pending->source_background = from_background;
  pending->runtime_key = key;
  pending->ext_id = ext_id;
  pending->source_view = view_id;
  pending->source_frame = frame_id;
  pending->source_req = req;
  extension_dispatch_to_targets(pending, ext_id, targets, msg_json, sender_json);
}

static std::string extension_tab_json(ExtensionRuntime* rt, View* tv, int index, bool active,
                                      const std::string& override_url) {
  std::string url = override_url;
  if (url.empty() && tv && tv->browser) {
    CefRefPtr<CefFrame> main = tv->browser->GetMainFrame();
    if (main) url = unmap_file_url(main->GetURL().ToString());
  }
  std::string title = tv ? tv->title : "";
  bool incognito = tv ? tv->in_private : false;
  bool sensitive = rt && (extension_has_permission(rt, "tabs") ||
                          extension_host_permission_matches(rt, url) ||
                          extension_active_tab_matches(rt, tv));
  std::string out = std::string("{\"id\":") + std::to_string(tv ? tv->id : 0) +
         ",\"index\":" + std::to_string(index) +
         ",\"windowId\":" + std::to_string(tv && tv->hidden_extension_tab ? tv->extension_window_id : 1) +
         ",\"active\":" + (active ? "true" : "false") +
         ",\"highlighted\":" + (active ? "true" : "false") +
         ",\"pinned\":false";
  if (sensitive) out += std::string(",\"url\":") + json_quote(url) + ",\"title\":" + json_quote(title);
  out += std::string(",\"status\":\"complete\",\"incognito\":") + (incognito ? "true" : "false") +
         ",\"audible\":false,\"discarded\":false}";
  return out;
}

struct ExtensionCtxMenuItem {
  std::string id, title, parent_id, type, icon_path;
  bool checked = false, enabled = true, visible = true;
  std::vector<std::string> contexts, document_patterns, target_patterns;
};

static std::string extension_ctx_id_value(CefRefPtr<CefValue> v) {
  if (!v) return "";
  if (v->GetType() == VTYPE_STRING) return v->GetString().ToString();
  if (v->GetType() == VTYPE_INT) return std::to_string(v->GetInt());
  return "";
}

static ExtensionCtxMenuItem extension_parse_ctx_item(const std::string& id, const std::string& raw) {
  ExtensionCtxMenuItem item;
  item.id = id;
  item.type = "normal";
  CefRefPtr<CefValue> parsed = CefParseJSON(raw, JSON_PARSER_RFC);
  CefRefPtr<CefDictionaryValue> props;
  if (parsed && parsed->GetType() == VTYPE_DICTIONARY) props = parsed->GetDictionary();
  if (!props) return item;
  item.title = props->GetString("title").ToString();
  std::string type = props->GetString("type").ToString();
  if (!type.empty()) item.type = type;
  if (props->HasKey("parentId")) item.parent_id = extension_ctx_id_value(props->GetValue("parentId"));
  if (props->HasKey("checked")) item.checked = props->GetBool("checked");
  if (props->HasKey("enabled")) item.enabled = props->GetBool("enabled");
  if (props->HasKey("visible")) item.visible = props->GetBool("visible");
  auto read_list = [&](const char* key, std::vector<std::string>* out) {
    if (!props->HasKey(key)) return;
    CefRefPtr<CefValue> lv = props->GetValue(key);
    if (!lv || lv->GetType() != VTYPE_LIST) return;
    CefRefPtr<CefListValue> list = lv->GetList();
    if (!list) return;
    for (size_t i = 0; i < list->GetSize(); i++) {
      CefRefPtr<CefValue> iv = list->GetValue(i);
      if (iv && iv->GetType() == VTYPE_STRING) out->push_back(iv->GetString().ToString());
    }
  };
  if (props->HasKey("icons")) {
    CefRefPtr<CefValue> iv = props->GetValue("icons");
    if (iv) {
      if (iv->GetType() == VTYPE_STRING) {
        item.icon_path = iv->GetString().ToString();
      } else if (iv->GetType() == VTYPE_LIST) {
        CefRefPtr<CefListValue> list = iv->GetList();
        int best_size = 100000;
        if (list) for (size_t i = 0; i < list->GetSize(); i++) {
          CefRefPtr<CefValue> e = list->GetValue(i);
          if (!e) continue;
          if (e->GetType() == VTYPE_STRING) {
            item.icon_path = e->GetString().ToString();
            break;
          }
          if (e->GetType() != VTYPE_DICTIONARY) continue;
          CefRefPtr<CefDictionaryValue> ed = e->GetDictionary();
          if (!ed) continue;
          std::string path = ed->HasKey("path") ? ed->GetString("path").ToString() : "";
          if (path.empty()) continue;
          int sz = ed->HasKey("size") ? ed->GetInt("size") : 16;
          int diff = sz > 16 ? sz - 16 : 16 - sz;
          if (item.icon_path.empty() || diff < best_size) {
            item.icon_path = path;
            best_size = diff;
          }
        }
      }
    }
  }
  read_list("contexts", &item.contexts);
  if (item.contexts.empty()) item.contexts.push_back("page");
  read_list("documentUrlPatterns", &item.document_patterns);
  read_list("targetUrlPatterns", &item.target_patterns);
  return item;
}

static std::string extension_ctx_media_type(cef_context_menu_media_type_t media) {
  switch (media) {
    case CM_MEDIATYPE_IMAGE: return "image";
    case CM_MEDIATYPE_VIDEO: return "video";
    case CM_MEDIATYPE_AUDIO: return "audio";
    case CM_MEDIATYPE_CANVAS: return "canvas";
    case CM_MEDIATYPE_FILE: return "file";
    case CM_MEDIATYPE_PLUGIN: return "plugin";
    default: return "none";
  }
}

static bool extension_ctx_pattern_matches(const std::string& pattern, const std::string& url) {
  if (pattern.empty() || url.empty()) return false;
  if (pattern == "<all_urls>" || pattern.find("://") != std::string::npos)
    return extension_pattern_match(pattern, url);
  return wildcard_match(pattern.c_str(), url.c_str());
}

static bool extension_ctx_item_matches(const ExtensionCtxMenuItem& item,
                                       CefRefPtr<CefContextMenuParams> params,
                                       CefRefPtr<CefFrame> frame) {
  if (!params) return false;
  const std::string page_url = unmap_file_url(params->GetPageUrl().ToString());
  const std::string link_url = params->GetLinkUrl().ToString();
  const std::string src_url = params->GetSourceUrl().ToString();
  const std::string selection = params->GetSelectionText().ToString();
  const std::string media_type = extension_ctx_media_type(params->GetMediaType());
  const bool editable = params->IsEditable();
  bool context_ok = false;
  for (const auto& ctx : item.contexts) {
    bool m = false;
    if (ctx == "all" || ctx == "page") m = true;
    else if (ctx == "selection") m = !selection.empty();
    else if (ctx == "link") m = !link_url.empty();
    else if (ctx == "editable") m = editable;
    else if (ctx == "image") m = media_type == "image" || params->HasImageContents();
    else if (ctx == "video") m = media_type == "video";
    else if (ctx == "audio") m = media_type == "audio";
    else if (ctx == "frame") m = frame && !frame->IsMain();
    if (m) { context_ok = true; break; }
  }
  if (!context_ok) return false;
  if (!item.document_patterns.empty()) {
    bool any = false;
    for (const auto& pat : item.document_patterns)
      if (extension_ctx_pattern_matches(pat, page_url)) { any = true; break; }
    if (!any) return false;
  }
  if (!item.target_patterns.empty()) {
    std::string target = !link_url.empty() ? link_url : (!src_url.empty() ? src_url : page_url);
    bool any = false;
    for (const auto& pat : item.target_patterns)
      if (extension_ctx_pattern_matches(pat, target)) { any = true; break; }
    if (!any) return false;
  }
  return true;
}

static void extension_add_context_menus(View* v, CefRefPtr<CefFrame> frame,
                                        CefRefPtr<CefContextMenuParams> params,
                                        CefRefPtr<CefMenuModel> model) {
  if (!v || !params || !model) return;
  v->extension_menu_commands.clear();
  v->extension_menu_icons.clear();
  // Extension commands must live in CEF's user command range so the menu
  // model keeps them enabled when rendered natively.
  int next_cmd = 27000;
  bool group_separator_added = false;
  const std::string page_url = unmap_file_url(params->GetPageUrl().ToString());
  const std::string frame_url = unmap_file_url(params->GetFrameUrl().ToString());
  const std::string link_url = params->GetLinkUrl().ToString();
  const std::string src_url = params->GetSourceUrl().ToString();
  const std::string selection = params->GetSelectionText().ToString();
  const bool editable = params->IsEditable();
  const std::string media_type = extension_ctx_media_type(params->GetMediaType());
  const uint32_t frame_id = extension_frame_id_for(v, frame);
  for (const auto& kv : v->extensions) {
    if (!kv.second.enabled) continue;
    auto rit = extension_runtimes.find(extension_runtime_key(v, kv.first));
    if (rit == extension_runtimes.end()) continue;
    ExtensionRuntime* rt = rit->second.get();
    if (!extension_has_permission(rt, "contextMenus")) continue;
    if (rt->context_menus.empty()) continue;
    std::map<std::string, ExtensionCtxMenuItem> items;
    for (const auto& ikv : rt->context_menus) {
      ExtensionCtxMenuItem item = extension_parse_ctx_item(ikv.first, ikv.second);
      if (item.visible) items[item.id] = item;
    }
    if (items.empty()) continue;
    std::map<std::string, std::vector<std::string>> children;
    std::vector<std::string> roots;
    for (const auto& ikv : items) {
      if (!ikv.second.parent_id.empty() && items.count(ikv.second.parent_id))
        children[ikv.second.parent_id].push_back(ikv.first);
      else
        roots.push_back(ikv.first);
    }
    std::function<void(const std::string&, CefRefPtr<CefMenuModel>, int)> add_node;
    add_node = [&](const std::string& item_id, CefRefPtr<CefMenuModel> target, int depth) {
      if (!target || depth > 8) return;
      auto iit = items.find(item_id);
      if (iit == items.end()) return;
      const ExtensionCtxMenuItem& item = iit->second;
      if (!extension_ctx_item_matches(item, params, frame)) return;
      if (!group_separator_added) {
        if (model->GetCount() > 0) model->AddSeparator();
        group_separator_added = true;
      }
      if (item.type == "separator") {
        target->AddSeparator();
        return;
      }
      auto kids_it = children.find(item.id);
      if (kids_it != children.end() && !kids_it->second.empty()) {
        int cmd = next_cmd++;
        CefRefPtr<CefMenuModel> sub = target->AddSubMenu(cmd, CefString(item.title));
        if (!item.enabled) target->SetEnabled(cmd, false);
        if (!item.icon_path.empty()) {
          std::string full_icon = extension_asset_path(rt, item.icon_path);
          if (!full_icon.empty()) v->extension_menu_icons[cmd] = full_icon;
        }
        for (const auto& kid : kids_it->second) add_node(kid, sub, depth + 1);
        return;
      }
      int cmd = next_cmd++;
      if (!item.icon_path.empty()) {
        std::string full_icon = extension_asset_path(rt, item.icon_path);
        if (!full_icon.empty()) v->extension_menu_icons[cmd] = full_icon;
      }
      if (item.type == "checkbox") {
        target->AddCheckItem(cmd, CefString(item.title));
        if (item.checked) target->SetChecked(cmd, true);
        if (!item.enabled) target->SetEnabled(cmd, false);
      } else if (item.type == "radio") {
        target->AddRadioItem(cmd, CefString(item.title), 0);
        if (item.checked) target->SetChecked(cmd, true);
        if (!item.enabled) target->SetEnabled(cmd, false);
      } else {
        target->AddItem(cmd, CefString(item.title));
        if (!item.enabled) target->SetEnabled(cmd, false);
      }
      View::ExtensionMenuCommand ec;
      ec.ext_id = rt->id;
      ec.item_id = item.id;
      ec.parent_id = item.parent_id;
      ec.type = item.type;
      ec.media_type = media_type;
      ec.link_url = link_url;
      ec.src_url = src_url;
      ec.page_url = page_url;
      ec.frame_url = frame_url;
      ec.selection_text = selection;
      ec.editable = editable;
      ec.was_checked = item.checked;
      ec.checked = item.type == "checkbox" ? !item.checked : true;
      ec.frame_id = frame_id;
      v->extension_menu_commands[cmd] = ec;
    };
    for (const auto& root : roots) add_node(root, model, 0);
  }
}

static bool extension_dispatch_menu_command(View* v, int command_id) {
  if (!v) return false;
  auto cit = v->extension_menu_commands.find(command_id);
  if (cit == v->extension_menu_commands.end()) return false;
  View::ExtensionMenuCommand cmd = cit->second;
  v->extension_menu_commands.erase(cit);
  auto rit = extension_runtimes.find(extension_runtime_key(v, cmd.ext_id));
  if (rit == extension_runtimes.end()) return true;
  ExtensionRuntime* rt = rit->second.get();
  bool was_checked = cmd.was_checked, now_checked = cmd.checked;
  if (cmd.type == "checkbox" || cmd.type == "radio") {
    auto nit = rt->context_menus.find(cmd.item_id);
    if (nit != rt->context_menus.end()) {
      CefRefPtr<CefValue> parsed = CefParseJSON(nit->second, JSON_PARSER_RFC);
      if (parsed && parsed->GetType() == VTYPE_DICTIONARY) {
        CefRefPtr<CefDictionaryValue> d = parsed->GetDictionary();
        if (d) {
          bool old = d->HasKey("checked") ? d->GetBool("checked") : false;
          was_checked = old;
          now_checked = cmd.type == "checkbox" ? !old : true;
          d->SetBool("checked", now_checked);
          CefRefPtr<CefValue> wrapped = CefValue::Create();
          wrapped->SetDictionary(d);
          nit->second = CefWriteJSON(wrapped, JSON_WRITER_DEFAULT).ToString();
        }
      }
    }
  }
  std::string info = "{";
  info += "\"menuItemId\":" + json_quote(cmd.item_id);
  if (!cmd.parent_id.empty()) info += ",\"parentMenuItemId\":" + json_quote(cmd.parent_id);
  info += ",\"mediaType\":" + json_quote(cmd.media_type);
  info += ",\"linkUrl\":" + json_quote(cmd.link_url);
  info += ",\"srcUrl\":" + json_quote(cmd.src_url);
  info += ",\"pageUrl\":" + json_quote(cmd.page_url);
  info += ",\"frameUrl\":" + json_quote(cmd.frame_url);
  info += ",\"selectionText\":" + json_quote(cmd.selection_text);
  info += ",\"editable\":" + std::string(cmd.editable ? "true" : "false");
  info += ",\"frameId\":" + std::to_string(cmd.frame_id);
  if (cmd.type == "checkbox" || cmd.type == "radio") {
    info += ",\"wasChecked\":" + std::string(was_checked ? "true" : "false");
    info += ",\"checked\":" + std::string(now_checked ? "true" : "false");
  }
  info += "}";
  int index = 0;
  for (uint32_t vid : rt->enabled_views) {
    if (vid == v->id) break;
    auto vit = views.find(vid);
    if (vit != views.end() && vit->second && !vit->second->hidden_extension_tab) index++;
  }
  bool active = extension_active_tab_matches(rt, v);
  std::string tab_json = extension_tab_json(rt, v, index, active);
  std::string js = "window.__wv2_ext_context_menu_clicked && window.__wv2_ext_context_menu_clicked(" +
                   json_quote(rt->id) + "," + json_quote(info) + "," + json_quote(tab_json) + ");";
  if (rt->background_browser && rt->background_ready) extension_eval_background(rt->key, js);
  for (uint32_t vid : rt->enabled_views) {
    auto vit = views.find(vid);
    if (vit == views.end() || !vit->second || !vit->second->browser) continue;
    View* vv = vit->second;
    CefRefPtr<CefFrame> main = vv->browser->GetMainFrame();
    std::string url = main ? main->GetURL().ToString() : "";
    if (url.rfind("wv2-extension://", 0) != 0 && url.rfind("chrome-extension://", 0) != 0) continue;
    for (const auto& fr : extension_view_frames(vv)) extension_run_in_frame(vv, fr.first, rt->id, js);
  }
  hlog("context_menu_extension_click ext=%s item=%s url=%s", rt->id.c_str(), cmd.item_id.c_str(), cmd.page_url.c_str());
  return true;
}

static void extension_navigate_view_later(uint32_t view_id, std::string url) {
  auto it = views.find(view_id);
  if (it == views.end() || !it->second || !it->second->browser) return;
  if (it->second->hidden_extension_tab) {
    it->second->hidden_initial_url = url;
    it->second->hidden_navigate_pending = false;
  }
  it->second->history_steps = 0;
  CefRefPtr<CefFrame> frame = it->second->browser->GetMainFrame();
  if (frame) frame->LoadURL(map_file_url(url));
}

static void extension_begin_hidden_navigation_by_id(uint32_t view_id) {
  auto it = views.find(view_id);
  if (it == views.end() || !it->second || !it->second->hidden_extension_tab) return;
  View* v = it->second;
  if (!v->browser || !v->hidden_navigate_pending || v->hidden_close_requested) return;
  v->hidden_navigate_pending = false;
  std::string url = v->hidden_initial_url.empty() ? "about:blank" : v->hidden_initial_url;
  CefRefPtr<CefFrame> frame = v->browser->GetMainFrame();
  if (frame) frame->LoadURL(map_file_url(url));
  hlog("hidden_tab_navigate id=%u url=%s", view_id, url.c_str());
}

static void extension_tabs_op(bool from_background, const std::string& runtime_key,
                              uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  uint32_t req = static_cast<uint32_t>(d->GetInt("req"));
  std::string op = d->GetString("op").ToString();
  std::string ext_id = d->GetString("ext").ToString();
  std::string key = runtime_key;
  ExtensionRuntime* rt = nullptr;
  if (from_background) {
    auto it = extension_runtimes.find(key);
    if (it != extension_runtimes.end()) rt = it->second.get();
    if (rt) ext_id = rt->id;
  } else {
    auto vit = views.find(view_id);
    if (vit != views.end() && vit->second) {
      key = extension_runtime_key(vit->second, ext_id);
      auto it = extension_runtimes.find(key);
      if (it != extension_runtimes.end()) rt = it->second.get();
    }
  }
  auto respond = [&](bool ok, const std::string& value) {
    extension_resolve_context(from_background, key, view_id, frame_id, req, ok, value);
  };
  if (!rt) { respond(false, "undefined"); return; }
  std::string profile_key = extension_runtime_profile_key(key);
  auto get_props = [&]() -> CefRefPtr<CefDictionaryValue> {
    if (!d->HasKey("props")) return nullptr;
    CefRefPtr<CefValue> pv = d->GetValue("props");
    if (pv && pv->GetType() == VTYPE_DICTIONARY) return pv->GetDictionary();
    return nullptr;
  };
  if (op == "create") {
    CefRefPtr<CefDictionaryValue> props = get_props();
    ExtensionVirtualTab tab;
    tab.id = next_extension_virtual_tab++;
    tab.profile_key = profile_key;
    tab.url = props ? props->GetString("url").ToString() : "";
    if (tab.url.empty()) tab.url = "about:blank";
    tab.window_id = props && props->HasKey("windowId") ? props->GetInt("windowId") : 1;
    tab.active = props && props->HasKey("active") ? props->GetBool("active") : false;
    tab.incognito = rt->in_private;
    if (tab.window_id != 1) {
      auto wit = extension_virtual_windows.find(tab.window_id);
      if (wit != extension_virtual_windows.end() && wit->second.profile_key == profile_key) {
        wit->second.tab_ids.push_back(tab.id);
        tab.incognito = wit->second.incognito;
      } else {
        tab.window_id = 1;
      }
    }
    extension_virtual_tabs[tab.id] = tab;
    extension_create_hidden_tab_view(rt, tab.id, tab.window_id, tab.active, tab.url);
    int index = 0;
    for (const auto& kv : extension_virtual_tabs)
      if (kv.second.profile_key == profile_key && kv.second.window_id == tab.window_id && kv.first != tab.id) index++;
    respond(true, extension_virtual_tab_json(tab, index, tab.active));
    return;
  }
  if (op == "remove") {
    std::vector<uint32_t> ids;
    if (d->HasKey("tabIds")) {
      CefRefPtr<CefValue> tv = d->GetValue("tabIds");
      if (tv && tv->GetType() == VTYPE_INT) ids.push_back(static_cast<uint32_t>(tv->GetInt()));
      else if (tv && tv->GetType() == VTYPE_LIST) {
        CefRefPtr<CefListValue> list = tv->GetList();
        if (list) for (size_t i = 0; i < list->GetSize(); i++) {
          CefRefPtr<CefValue> item = list->GetValue(i);
          if (item && item->GetType() == VTYPE_INT) ids.push_back(static_cast<uint32_t>(item->GetInt()));
        }
      }
    }
    for (uint32_t id : ids) {
      auto vit = extension_virtual_tabs.find(id);
      if (vit == extension_virtual_tabs.end() || vit->second.profile_key != profile_key) continue;
      int wid = vit->second.window_id;
      auto wit = extension_virtual_windows.find(wid);
      if (wit != extension_virtual_windows.end()) {
        auto& tv = wit->second.tab_ids;
        tv.erase(std::remove(tv.begin(), tv.end(), id), tv.end());
      }
      extension_virtual_tabs.erase(vit);
      extension_close_hidden_tab_view(id);
    }
    respond(true, "undefined");
    return;
  }
  uint32_t tab_id = d->HasKey("tabId") ? static_cast<uint32_t>(d->GetInt("tabId")) : 0;
  if (op == "duplicate") {
    ExtensionVirtualTab nt;
    nt.id = next_extension_virtual_tab++;
    nt.profile_key = profile_key;
    nt.incognito = rt->in_private;
    auto vtab = extension_virtual_tabs.find(tab_id);
    if (vtab != extension_virtual_tabs.end() && vtab->second.profile_key == profile_key) {
      View* srcv = nullptr;
      auto svit = views.find(tab_id);
      if (svit != views.end()) srcv = svit->second;
      nt.url = extension_virtual_tab_actual_url(vtab->second, srcv);
      nt.title = extension_virtual_tab_actual_title(vtab->second, srcv);
      nt.window_id = vtab->second.window_id;
      nt.incognito = vtab->second.incognito;
      if (nt.window_id != 1) {
        auto wit = extension_virtual_windows.find(nt.window_id);
        if (wit != extension_virtual_windows.end()) wit->second.tab_ids.push_back(nt.id);
        else nt.window_id = 1;
      }
    } else {
      auto vvit = views.find(tab_id);
      if (vvit == views.end() || !vvit->second || !rt->enabled_views.count(tab_id)) {
        respond(false, "undefined");
        return;
      }
      CefRefPtr<CefFrame> main = vvit->second->browser ? vvit->second->browser->GetMainFrame() : nullptr;
      nt.url = main ? unmap_file_url(main->GetURL().ToString()) : "";
      nt.title = vvit->second->title;
      nt.window_id = 1;
      nt.incognito = vvit->second->in_private;
    }
    extension_virtual_tabs[nt.id] = nt;
    extension_create_hidden_tab_view(rt, nt.id, nt.window_id, false, nt.url);
    respond(true, extension_virtual_tab_json(nt, 0, false));
    return;
  }
  if (op == "getCurrent" || !tab_id) {
    if (!from_background) tab_id = view_id;
    else if (op == "getCurrent") tab_id = extension_first_primary_view_id(rt);
  }
  if (!tab_id && op != "getCurrent")
    tab_id = extension_first_primary_view_id(rt);
  auto vt = extension_virtual_tabs.find(tab_id);
  if (vt != extension_virtual_tabs.end() && vt->second.profile_key == profile_key) {
    auto hv = views.find(tab_id);
    View* hview = hv == views.end() ? nullptr : hv->second;
    if (op == "get") { respond(true, extension_virtual_tab_json(vt->second, 0, vt->second.active)); return; }
    if (op == "update") {
      CefRefPtr<CefDictionaryValue> props = get_props();
      if (props && props->HasKey("url")) {
        std::string url = props->GetString("url").ToString();
        if (!url.empty()) {
          vt->second.url = url;
          CefPostTask(TID_UI, base::BindOnce(&extension_navigate_view_later, tab_id, url));
        }
      }
      if (props && props->HasKey("title")) vt->second.title = props->GetString("title").ToString();
      if (props && props->HasKey("muted") && hview && hview->browser)
        hview->browser->GetHost()->SetAudioMuted(props->GetBool("muted"));
      respond(true, extension_virtual_tab_json(vt->second, 0, vt->second.active));
      return;
    }
    if (op == "reload") { if (hview && hview->browser) hview->browser->Reload(); respond(true, "undefined"); return; }
    if (op == "goBack") { if (hview && hview->browser) hview->browser->GoBack(); respond(true, "undefined"); return; }
    if (op == "goForward") { if (hview && hview->browser) hview->browser->GoForward(); respond(true, "undefined"); return; }
    respond(false, "undefined");
    return;
  }
  auto vit = views.find(tab_id);
  View* tv = (vit != views.end()) ? vit->second : nullptr;
  if (!tv || !rt->enabled_views.count(tab_id)) { respond(false, "undefined"); return; }
  int index = 0;
  for (uint32_t id : rt->enabled_views) {
    if (id == tab_id) break;
    index++;
  }
  bool active = tab_id == extension_first_primary_view_id(rt);
  if (op == "get" || op == "getCurrent") {
    respond(true, extension_tab_json(rt, tv, index, active));
    return;
  }
  if (op == "update") {
    std::string override_url;
    CefRefPtr<CefDictionaryValue> props = get_props();
    if (props) {
      if (props->HasKey("url")) {
        std::string url = props->GetString("url").ToString();
        if (!url.empty()) {
          override_url = url;
          CefPostTask(TID_UI, base::BindOnce(&extension_navigate_view_later, tab_id, url));
        }
      }
      if (props->HasKey("muted") && tv->browser)
        tv->browser->GetHost()->SetAudioMuted(props->GetBool("muted"));
    }
    respond(true, extension_tab_json(rt, tv, index, active, override_url));
    return;
  }
  if (op == "reload") { if (tv->browser) tv->browser->Reload(); respond(true, "undefined"); return; }
  if (op == "goBack") { if (tv->browser) tv->browser->GoBack(); respond(true, "undefined"); return; }
  if (op == "goForward") { if (tv->browser) tv->browser->GoForward(); respond(true, "undefined"); return; }
  respond(false, "undefined");
}

static void extension_windows_op(bool from_background, const std::string& runtime_key,
                                 uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  uint32_t req = static_cast<uint32_t>(d->GetInt("req"));
  std::string op = d->GetString("winOp").ToString();
  std::string ext_id = d->GetString("ext").ToString();
  std::string key = runtime_key;
  ExtensionRuntime* rt = nullptr;
  if (from_background) {
    auto it = extension_runtimes.find(key);
    if (it != extension_runtimes.end()) rt = it->second.get();
    if (rt) ext_id = rt->id;
  } else {
    auto vit = views.find(view_id);
    if (vit != views.end() && vit->second) {
      key = extension_runtime_key(vit->second, ext_id);
      auto it = extension_runtimes.find(key);
      if (it != extension_runtimes.end()) rt = it->second.get();
    }
  }
  auto respond = [&](bool ok, const std::string& value) {
    extension_resolve_context(from_background, key, view_id, frame_id, req, ok, value);
  };
  if (!rt) { respond(false, "undefined"); return; }
  std::string profile_key = extension_runtime_profile_key(key);
  auto build_primary_window = [&](bool populate) -> std::string {
    std::string tabs = "[]";
    bool incognito = false;
    if (populate) {
      tabs = "[";
      bool first = true;
      int index = 0;
      for (uint32_t vid : rt->enabled_views) {
        auto vit = views.find(vid);
        if (vit == views.end() || !vit->second) continue;
        if (vit->second->hidden_extension_tab) continue;
        if (!first) tabs += ",";
        first = false;
        tabs += extension_tab_json(rt, vit->second, index, index == 0);
        if (!incognito) incognito = vit->second->in_private;
        index++;
      }
      for (const auto& kv : extension_virtual_tabs) {
        if (kv.second.profile_key != profile_key || kv.second.window_id != 1) continue;
        if (!first) tabs += ",";
        first = false;
        tabs += extension_virtual_tab_json(kv.second, index, kv.second.active);
        if (!incognito) incognito = kv.second.incognito;
        index++;
      }
      tabs += "]";
    } else {
      uint32_t primary = extension_first_primary_view_id(rt);
      auto vit = views.find(primary);
      if (vit != views.end() && vit->second) incognito = vit->second->in_private;
    }
    return std::string("{\"id\":1,\"focused\":true,\"top\":0,\"left\":0,\"width\":800,\"height\":600,"
                       "\"incognito\":") + (incognito ? "true" : "false") +
           ",\"type\":\"normal\",\"state\":\"normal\"" +
           (populate ? ",\"tabs\":" + tabs : "") + "}";
  };
  auto get_query_populate = [&]() -> bool {
    if (!d->HasKey("query")) return false;
    CefRefPtr<CefValue> qv = d->GetValue("query");
    if (!qv || qv->GetType() != VTYPE_DICTIONARY) return false;
    CefRefPtr<CefDictionaryValue> q = qv->GetDictionary();
    return q && q->HasKey("populate") ? q->GetBool("populate") : false;
  };
  if (op == "getAll") {
    bool populate = get_query_populate();
    std::string out = "[" + build_primary_window(populate);
    for (const auto& kv : extension_virtual_windows) {
      if (kv.second.profile_key != profile_key) continue;
      out += "," + extension_virtual_window_json(kv.second, populate);
    }
    out += "]";
    respond(true, out);
    return;
  }
  if (op == "get") {
    int window_id = d->HasKey("windowId") ? d->GetInt("windowId") : 1;
    if (window_id == -2) window_id = 1;
    if (window_id == 1) { respond(true, build_primary_window(false)); return; }
    auto wit = extension_virtual_windows.find(window_id);
    if (wit == extension_virtual_windows.end() || wit->second.profile_key != profile_key) {
      respond(true, "null");
      return;
    }
    respond(true, extension_virtual_window_json(wit->second, false));
    return;
  }
  if (op == "getCurrent" || op == "getLastFocused") {
    respond(true, build_primary_window(false));
    return;
  }
  if (op == "update") {
    int window_id = d->HasKey("windowId") ? d->GetInt("windowId") : 1;
    if (window_id != 1) {
      auto wit = extension_virtual_windows.find(window_id);
      if (wit != extension_virtual_windows.end() && wit->second.profile_key == profile_key) {
        respond(true, extension_virtual_window_json(wit->second, false));
        return;
      }
    }
    respond(true, build_primary_window(false));
    return;
  }
  if (op == "create") {
    CefRefPtr<CefDictionaryValue> props;
    if (d->HasKey("props")) {
      CefRefPtr<CefValue> pv = d->GetValue("props");
      if (pv && pv->GetType() == VTYPE_DICTIONARY) props = pv->GetDictionary();
    }
    ExtensionVirtualWindow win;
    win.id = next_extension_virtual_window++;
    win.profile_key = profile_key;
    win.incognito = props && props->HasKey("incognito") ? props->GetBool("incognito") : rt->in_private;
    std::string url = props ? props->GetString("url").ToString() : "";
    if (url.empty()) url = "about:blank";
    ExtensionVirtualTab tab;
    tab.id = next_extension_virtual_tab++;
    tab.profile_key = profile_key;
    tab.url = url;
    tab.window_id = win.id;
    tab.active = true;
    tab.incognito = win.incognito;
    win.tab_ids.push_back(tab.id);
    extension_virtual_tabs[tab.id] = tab;
    extension_virtual_windows[win.id] = win;
    extension_create_hidden_tab_view(rt, tab.id, win.id, true, tab.url);
    respond(true, extension_virtual_window_json(win, true));
    return;
  }
  if (op == "remove") {
    int window_id = d->HasKey("windowId") ? d->GetInt("windowId") : 0;
    auto wit = extension_virtual_windows.find(window_id);
    if (wit != extension_virtual_windows.end() && wit->second.profile_key == profile_key) {
      std::vector<uint32_t> tab_ids = wit->second.tab_ids;
      for (uint32_t tid : tab_ids) extension_virtual_tabs.erase(tid);
      extension_virtual_windows.erase(wit);
      for (uint32_t tid : tab_ids) extension_close_hidden_tab_view(tid);
    }
    respond(true, "undefined");
    return;
  }
  respond(false, "undefined");
}

static void extension_runtime_op(bool from_background, const std::string& runtime_key,
                                 uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  uint32_t req = static_cast<uint32_t>(d->GetInt("req"));
  std::string op = d->GetString("op").ToString();
  std::string ext_id = d->GetString("ext").ToString();
  std::string key = runtime_key;
  ExtensionRuntime* rt = nullptr;
  if (from_background) {
    auto it = extension_runtimes.find(key);
    if (it != extension_runtimes.end()) rt = it->second.get();
    if (rt) ext_id = rt->id;
  } else {
    auto vit = views.find(view_id);
    if (vit != views.end() && vit->second) {
      key = extension_runtime_key(vit->second, ext_id);
      auto it = extension_runtimes.find(key);
      if (it != extension_runtimes.end()) rt = it->second.get();
    }
  }
  auto respond = [&](bool ok, const std::string& value) {
    extension_resolve_context(from_background, key, view_id, frame_id, req, ok, value);
  };
  if (!rt) { respond(false, "undefined"); return; }
  if (op == "openOptionsPage") {
    std::string page = extension_options_page_for_manifest(rt->manifest_json);
    if (page.empty()) { respond(false, "undefined"); return; }
    while (!page.empty() && page[0] == '/') page.erase(0, 1);
    uint32_t target_view = 0;
    if (!from_background && views.count(view_id) && rt->enabled_views.count(view_id)) target_view = view_id;
    else target_view = extension_first_primary_view_id(rt);
    if (!target_view) { respond(false, "undefined"); return; }
    std::string url = "chrome-extension://" + rt->id + "/" + page;
    respond(true, "undefined");
    CefPostTask(TID_UI, base::BindOnce(&extension_navigate_view_later, target_view, url));
    return;
  }
  if (op == "windows") {
    extension_windows_op(from_background, key, view_id, frame_id, d);
    return;
  }
  respond(false, "undefined");
}

static void extension_reject_context(bool from_background, const std::string& key,
                                     uint32_t view_id, uint32_t frame_id,
                                     uint32_t req, const std::string& error) {
  std::string js = "window.__wv2_ext_reject && window.__wv2_ext_reject(" +
                   std::to_string(req) + "," + json_quote(error) + ");";
  extension_eval_target(from_background, key, view_id, frame_id, js);
}

static void extension_exec_script(bool from_background, const std::string& runtime_key,
                                  uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  uint32_t req = static_cast<uint32_t>(d->GetInt("req"));
  std::string ext_id = d->GetString("ext").ToString();
  std::string key = runtime_key;
  ExtensionRuntime* rt = nullptr;
  if (from_background) {
    auto it = extension_runtimes.find(key);
    if (it != extension_runtimes.end()) rt = it->second.get();
    if (rt) ext_id = rt->id;
  } else {
    auto vit = views.find(view_id);
    if (vit != views.end() && vit->second) {
      key = extension_runtime_key(vit->second, ext_id);
      auto it = extension_runtimes.find(key);
      if (it != extension_runtimes.end()) rt = it->second.get();
    }
  }
  auto reject = [&](const std::string& error) {
    extension_reject_context(from_background, key, view_id, frame_id, req, error);
  };
  if (!rt) { reject("no extension runtime"); return; }
  uint32_t tab_id = static_cast<uint32_t>(d->GetInt("tabId"));
  if (!tab_id) {
    if (!from_background) tab_id = view_id;
    else tab_id = extension_first_primary_view_id(rt);
  }
  auto vit = views.find(tab_id);
  if (vit == views.end() || !vit->second || !rt->enabled_views.count(tab_id)) {
    reject("No tab with id");
    return;
  }
  View* tv = vit->second;
  std::string api = d->GetString("api").ToString();
  if (api == "scripting" && !extension_has_permission(rt, "scripting")) {
    reject("scripting permission required");
    return;
  }
  std::string target_url;
  if (tv->browser && tv->browser->GetMainFrame())
    target_url = unmap_file_url(tv->browser->GetMainFrame()->GetURL().ToString());
  bool own_extension_page = target_url.rfind("chrome-extension://" + rt->id + "/", 0) == 0 ||
                            target_url.rfind("wv2-extension://" + rt->id + "/", 0) == 0;
  if (!own_extension_page && !extension_host_permission_matches(rt, target_url) &&
      !extension_active_tab_matches(rt, tv)) {
    reject("Cannot access contents of the page. Extension manifest must request permission to access the respective host.");
    return;
  }
  uint32_t want_frame = d->HasKey("frameId") ? static_cast<uint32_t>(d->GetInt("frameId")) : 0;
  std::string code = d->GetString("code").ToString();
  if (code.empty()) { reject("Invalid script"); return; }
  ExtEvalTarget target;
  target.background = from_background;
  target.runtime_key = key;
  target.view = view_id;
  target.frame = frame_id;
  target.req = req;
  if (want_frame == 0) {
    if (!tv->browser) { reject("No browser"); return; }
    CefRefPtr<CefDictionaryValue> params = CefDictionaryValue::Create();
    params->SetString("expression", code);
    params->SetBool("returnByValue", true);
    params->SetBool("awaitPromise", true);
    int id = tv->browser->GetHost()->ExecuteDevToolsMethod(0, "Runtime.evaluate", params);
    if (!id) { reject("could not evaluate script"); return; }
    View::ExtEvalRequest er;
    er.background = from_background;
    er.runtime_key = key;
    er.view = view_id;
    er.frame = frame_id;
    er.req = req;
    tv->ext_eval_requests[id] = er;
  } else {
    CefRefPtr<CefFrame> frame = view_frame(tv, want_frame);
    if (!frame) { reject("No frame with id"); return; }
    std::string token = random_token();
    target.eval_view = tv->id;
    target.eval_frame = want_frame;
    pending_ext_frame_evals[token] = target;
    std::string js = "window.__wv2 && window.__wv2.evalFrame(" + json_quote(token) + "," + json_quote(code) + ")";
    frame->ExecuteJavaScript(js, "", 0);
  }
}

static void extension_dnr_op(bool from_background, const std::string& runtime_key,
                             uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  uint32_t req = static_cast<uint32_t>(d->GetInt("req"));
  std::string op = d->GetString("op").ToString();
  std::string ext_id = d->GetString("ext").ToString();
  std::string key = runtime_key;
  ExtensionRuntime* rt = nullptr;
  if (from_background) {
    auto it = extension_runtimes.find(key);
    if (it != extension_runtimes.end()) rt = it->second.get();
    if (rt) ext_id = rt->id;
  } else {
    auto vit = views.find(view_id);
    if (vit != views.end() && vit->second) {
      key = extension_runtime_key(vit->second, ext_id);
      auto it = extension_runtimes.find(key);
      if (it != extension_runtimes.end()) rt = it->second.get();
    }
  }
  auto respond = [&](bool ok, const std::string& value) {
    extension_resolve_context(from_background, key, view_id, frame_id, req, ok, value);
  };
  if (!rt) { respond(false, "undefined"); return; }
  if (!extension_has_permission(rt, "declarativeNetRequest") &&
      !extension_has_permission(rt, "declarativeNetRequestWithHostAccess")) {
    extension_reject_context(from_background, key, view_id, frame_id, req, "declarativeNetRequest permission required");
    return;
  }
  if (op == "getDynamicRules") { respond(true, dnr_rules_json(rt->dnr_dynamic)); return; }
  if (op == "getSessionRules") { respond(true, dnr_rules_json(rt->dnr_session)); return; }
  if (op == "updateDynamicRules" || op == "updateSessionRules") {
    bool dynamic = (op == "updateDynamicRules");
    std::vector<DnrRule>& target = dynamic ? rt->dnr_dynamic : rt->dnr_session;
    CefRefPtr<CefDictionaryValue> options;
    if (d->HasKey("options")) {
      CefRefPtr<CefValue> ov = d->GetValue("options");
      if (ov && ov->GetType() == VTYPE_DICTIONARY) options = ov->GetDictionary();
    }
    std::set<int> remove_ids;
    if (options && options->HasKey("removeRuleIds")) {
      CefRefPtr<CefValue> rv = options->GetValue("removeRuleIds");
      if (rv && rv->GetType() == VTYPE_LIST) {
        CefRefPtr<CefListValue> rl = rv->GetList();
        if (rl) for (size_t i = 0; i < rl->GetSize(); i++) {
          CefRefPtr<CefValue> item = rl->GetValue(i);
          if (item && item->GetType() == VTYPE_INT) remove_ids.insert(item->GetInt());
        }
      }
    }
    std::vector<DnrRule> next;
    for (const auto& rule : target) {
      if (!remove_ids.count(rule.id)) next.push_back(rule);
    }
    if (options && options->HasKey("addRules")) {
      std::vector<DnrRule> added = dnr_parse_rules(options->GetValue("addRules"));
      for (auto& rule : added) next.push_back(std::move(rule));
    }
    target = std::move(next);
    if (dynamic) extension_save_dnr(rt);
    dnr_clear_allow_all();
    respond(true, "undefined");
    return;
  }
  if (op == "getEnabledRulesets") {
    std::string out = "[";
    bool first = true;
    for (const auto& set : rt->dnr_static) {
      if (!set.enabled) continue;
      if (!first) out += ",";
      first = false;
      out += json_quote(set.id);
    }
    out += "]";
    respond(true, out);
    return;
  }
  if (op == "updateEnabledRulesets") {
    CefRefPtr<CefDictionaryValue> options;
    if (d->HasKey("options")) {
      CefRefPtr<CefValue> ov = d->GetValue("options");
      if (ov && ov->GetType() == VTYPE_DICTIONARY) options = ov->GetDictionary();
    }
    if (options) {
      std::vector<std::string> enable_ids, disable_ids;
      dnr_read_string_list(options, "enableRulesetIds", &enable_ids);
      dnr_read_string_list(options, "disableRulesetIds", &disable_ids);
      for (auto& set : rt->dnr_static) {
        for (const auto& id : enable_ids) if (set.id == id) set.enabled = true;
        for (const auto& id : disable_ids) if (set.id == id) set.enabled = false;
      }
      dnr_clear_allow_all();
    }
    respond(true, "undefined");
    return;
  }
  if (op == "isRegexSupported") {
    bool supported = true;
    std::string reason;
    CefRefPtr<CefDictionaryValue> info;
    if (d->HasKey("info")) {
      CefRefPtr<CefValue> iv = d->GetValue("info");
      if (iv && iv->GetType() == VTYPE_DICTIONARY) info = iv->GetDictionary();
    }
    std::string regex = info ? info->GetString("regex").ToString() : "";
    bool icase = info ? info->GetBool("isCaseSensitive") == false : true;
    try {
      std::regex::flag_type flags = std::regex_constants::ECMAScript;
      if (icase) flags |= std::regex_constants::icase;
      std::regex re(regex, flags);
      (void)re;
    } catch (...) {
      supported = false;
      reason = "syntaxError";
    }
    std::string out = std::string("{\"isSupported\":") + (supported ? "true" : "false") +
                      ",\"reason\":" + json_quote(reason) + "}";
    respond(true, out);
    return;
  }
  respond(false, "undefined");
}

static double extension_now_epoch_ms() {
  return std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(
      std::chrono::system_clock::now().time_since_epoch()).count();
}

static void extension_alarm_event_ui(std::string runtime_key, std::string alarm_json) {
  auto it = extension_runtimes.find(runtime_key);
  if (it == extension_runtimes.end()) return;
  ExtensionRuntime* rt = it->second.get();
  std::string js = "window.__wv2_ext_alarm_fire && window.__wv2_ext_alarm_fire(" +
                   json_quote(rt->id) + "," + json_quote(alarm_json) + ");";
  if (rt->background_browser && rt->background_ready) extension_eval_background(rt->key, js);
  for (uint32_t vid : rt->enabled_views) {
    auto vit = views.find(vid);
    if (vit == views.end() || !vit->second || !vit->second->browser) continue;
    CefRefPtr<CefFrame> main = vit->second->browser->GetMainFrame();
    std::string url = main ? main->GetURL().ToString() : "";
    if (url.rfind("wv2-extension://", 0) != 0 && url.rfind("chrome-extension://", 0) != 0) continue;
    for (const auto& fr : extension_view_frames(vit->second)) extension_run_in_frame(vit->second, fr.first, rt->id, js);
  }
}

static std::string extension_alarm_json(const std::string& name, const ExtensionRuntime::ExtensionAlarm& alarm) {
  std::string out = std::string("{\"name\":") + json_quote(name) +
                    ",\"scheduledTime\":" + std::to_string(static_cast<long long>(alarm.scheduled_time));
  if (alarm.period_in_minutes > 0)
    out += ",\"periodInMinutes\":" + std::to_string(alarm.period_in_minutes);
  out += "}";
  return out;
}

static void extension_alarm_check_ui(std::string runtime_key, uint64_t generation);

static void extension_schedule_alarm_check(const std::string& runtime_key) {
  auto it = extension_runtimes.find(runtime_key);
  if (it == extension_runtimes.end()) return;
  ExtensionRuntime* rt = it->second.get();
  uint64_t generation = ++rt->alarm_generation;
  double now = extension_now_epoch_ms();
  double next = 0;
  bool have = false;
  for (const auto& kv : rt->alarms) {
    if (kv.second.scheduled_time <= now + 1) {
      CefPostDelayedTask(TID_UI, base::BindOnce(&extension_alarm_check_ui, runtime_key, generation), 0);
      return;
    }
    if (!have || kv.second.scheduled_time < next) { next = kv.second.scheduled_time; have = true; }
  }
  if (!have) return;
  int64_t delay = static_cast<int64_t>(next - now);
  if (delay < 1) delay = 1;
  CefPostDelayedTask(TID_UI, base::BindOnce(&extension_alarm_check_ui, runtime_key, generation), delay);
}

static void extension_alarm_check_ui(std::string runtime_key, uint64_t generation) {
  auto it = extension_runtimes.find(runtime_key);
  if (it == extension_runtimes.end()) return;
  ExtensionRuntime* rt = it->second.get();
  if (rt->alarm_generation != generation) return;
  double now = extension_now_epoch_ms();
  std::vector<std::string> events;
  for (auto ait = rt->alarms.begin(); ait != rt->alarms.end();) {
    if (ait->second.scheduled_time <= now + 1) {
      events.push_back(extension_alarm_json(ait->first, ait->second));
      if (ait->second.period_in_minutes > 0) {
        ait->second.scheduled_time += ait->second.period_in_minutes * 60000.0;
        ++ait;
      } else {
        ait = rt->alarms.erase(ait);
      }
    } else {
      ++ait;
    }
  }
  if (!events.empty()) {
    for (const auto& json : events) extension_alarm_event_ui(runtime_key, json);
  }
  extension_schedule_alarm_check(runtime_key);
}

static void extension_alarms_op(bool from_background, const std::string& runtime_key,
                                uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  uint32_t req = static_cast<uint32_t>(d->GetInt("req"));
  std::string op = d->GetString("op").ToString();
  std::string ext_id = d->GetString("ext").ToString();
  std::string key = runtime_key;
  ExtensionRuntime* rt = nullptr;
  if (from_background) {
    auto it = extension_runtimes.find(key);
    if (it != extension_runtimes.end()) rt = it->second.get();
    if (rt) ext_id = rt->id;
  } else {
    auto vit = views.find(view_id);
    if (vit != views.end() && vit->second) {
      key = extension_runtime_key(vit->second, ext_id);
      auto it = extension_runtimes.find(key);
      if (it != extension_runtimes.end()) rt = it->second.get();
    }
  }
  auto respond = [&](bool ok, const std::string& value) {
    extension_resolve_context(from_background, key, view_id, frame_id, req, ok, value);
  };
  if (!rt) { respond(false, "undefined"); return; }
  if (!extension_has_permission(rt, "alarms")) {
    extension_reject_context(from_background, key, view_id, frame_id, req, "alarms permission required");
    return;
  }
  std::string name = d->GetString("name").ToString();
  if (op == "create") {
    CefRefPtr<CefDictionaryValue> info;
    if (d->HasKey("info")) {
      CefRefPtr<CefValue> iv = d->GetValue("info");
      if (iv && iv->GetType() == VTYPE_DICTIONARY) info = iv->GetDictionary();
    }
    double now = extension_now_epoch_ms();
    double scheduled = now + 60000.0;
    double period_min = 0;
    if (info) {
      if (info->HasKey("when")) {
        CefRefPtr<CefValue> wv = info->GetValue("when");
        if (wv) scheduled = wv->GetType() == VTYPE_DOUBLE ? wv->GetDouble() : (double)wv->GetInt();
      } else if (info->HasKey("delayInMinutes")) {
        CefRefPtr<CefValue> dv = info->GetValue("delayInMinutes");
        double dmin = dv ? (dv->GetType() == VTYPE_DOUBLE ? dv->GetDouble() : (double)dv->GetInt()) : 0;
        scheduled = now + dmin * 60000.0;
      }
      if (info->HasKey("periodInMinutes")) {
        CefRefPtr<CefValue> pv = info->GetValue("periodInMinutes");
        if (pv) period_min = pv->GetType() == VTYPE_DOUBLE ? pv->GetDouble() : (double)pv->GetInt();
      }
      if (period_min > 0 && !info->HasKey("when") && !info->HasKey("delayInMinutes")) {
        scheduled = now + period_min * 60000.0;
      }
    }
    if (scheduled < now) scheduled = now + 1;
    ExtensionRuntime::ExtensionAlarm alarm;
    alarm.name = name;
    alarm.scheduled_time = scheduled;
    alarm.period_in_minutes = period_min;
    rt->alarms[name] = alarm;
    extension_schedule_alarm_check(key);
    respond(true, "undefined");
    return;
  }
  if (op == "get") {
    auto it = rt->alarms.find(name);
    if (it == rt->alarms.end()) respond(true, "undefined");
    else respond(true, extension_alarm_json(it->first, it->second));
    return;
  }
  if (op == "getAll") {
    std::string out = "[";
    bool first = true;
    for (const auto& kv : rt->alarms) {
      if (!first) out += ",";
      first = false;
      out += extension_alarm_json(kv.first, kv.second);
    }
    out += "]";
    respond(true, out);
    return;
  }
  if (op == "clear") {
    bool removed = rt->alarms.erase(name) > 0;
    extension_schedule_alarm_check(key);
    respond(true, removed ? "true" : "false");
    return;
  }
  if (op == "clearAll") {
    rt->alarms.clear();
    extension_schedule_alarm_check(key);
    respond(true, "true");
    return;
  }
  respond(false, "undefined");
}

static std::string os_shell_quote(const std::string& value) {
  std::string out = "'";
  for (char c : value) {
    if (c == '\'') out += "'\\''";
    else out += c;
  }
  out += "'";
  return out;
}

static bool os_run_capture(const std::string& command, std::string* output) {
  FILE* f = popen(command.c_str(), "r");
  if (!f) return false;
  if (output) output->clear();
  char buf[4096];
  size_t n = 0;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
    if (output) output->append(buf, n);
  int status = pclose(f);
  return status == 0;
}

struct OsNotificationTarget {
  std::string runtime_key;
  std::string notification_id;
};

static std::mutex os_notify_index_lock;
static std::map<uint32_t, OsNotificationTarget> os_notify_index;
static std::atomic<bool> os_notify_monitor_started{false};

static void extension_notification_broadcast_js(ExtensionRuntime* rt, const std::string& js) {
  if (!rt) return;
  if (rt->background_browser && rt->background_ready) extension_eval_background(rt->key, js);
  for (uint32_t vid : rt->enabled_views) {
    auto vit = views.find(vid);
    if (vit == views.end() || !vit->second || !vit->second->browser) continue;
    View* vv = vit->second;
    CefRefPtr<CefFrame> main = vv->browser->GetMainFrame();
    std::string url = main ? main->GetURL().ToString() : "";
    if (url.rfind("wv2-extension://", 0) != 0 && url.rfind("chrome-extension://", 0) != 0) continue;
    for (const auto& fr : extension_view_frames(vv)) extension_run_in_frame(vv, fr.first, rt->id, js);
  }
}

static void os_notify_clicked_ui(std::string runtime_key, std::string id, int button_index,
                                 bool is_button) {
  auto it = extension_runtimes.find(runtime_key);
  if (it == extension_runtimes.end()) return;
  ExtensionRuntime* rt = it->second.get();
  std::string js = "window.__wv2_ext_notification_event && window.__wv2_ext_notification_event(" +
                   json_quote(rt->id) + "," +
                   json_quote(is_button ? "onButtonClicked" : "onClicked") + "," +
                   json_quote(id) + "," + std::to_string(button_index) + ",0);";
  extension_notification_broadcast_js(rt, js);
  hlog("notification_os_event id=%s event=%s index=%d", id.c_str(),
       is_button ? "onButtonClicked" : "onClicked", button_index);
}

static void os_notify_closed_ui(std::string runtime_key, std::string id, bool by_user,
                                uint32_t os_id) {
  auto it = extension_runtimes.find(runtime_key);
  if (it == extension_runtimes.end()) return;
  ExtensionRuntime* rt = it->second.get();
  rt->notifications.erase(id);
  auto oit = rt->notification_os_ids.find(id);
  if (oit != rt->notification_os_ids.end() && oit->second == os_id)
    rt->notification_os_ids.erase(oit);
  std::string js = "window.__wv2_ext_notification_event && window.__wv2_ext_notification_event(" +
                   json_quote(rt->id) + "," + json_quote("onClosed") + "," +
                   json_quote(id) + ",0," + (by_user ? "1" : "0") + ");";
  extension_notification_broadcast_js(rt, js);
  hlog("notification_os_event id=%s event=onClosed byUser=%d", id.c_str(), by_user ? 1 : 0);
}

static bool os_notify_parse_u32(const std::string& line, uint32_t* value) {
  if (line.rfind("uint32 ", 0) != 0) return false;
  *value = static_cast<uint32_t>(strtoul(line.c_str() + 7, nullptr, 10));
  return true;
}

static std::string os_notify_parse_string(const std::string& line) {
  std::string value = line;
  if (value.rfind("string ", 0) == 0) value = value.substr(7);
  if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
    value = value.substr(1, value.size() - 2);
  std::string out;
  for (size_t i = 0; i < value.size(); i++) {
    if (value[i] == '\\' && i + 1 < value.size()) { out += value[++i]; continue; }
    out += value[i];
  }
  return out;
}

// Web page notifications shown on the desktop: desktop id -> view and page id
struct PageNotifyTarget {
  uint32_t view = 0;
  std::string id;
};
static std::map<uint32_t, PageNotifyTarget> page_notify_index;   // under os_notify_index_lock
static void page_notification_os_event(uint32_t view_id, std::string id, bool clicked, uint32_t os_id);

static void os_notify_handle_signal(const std::string& member, const std::vector<std::string>& args) {
  {
    uint32_t os_id = 0, reason = 0;
    if (args.size() >= 2 && os_notify_parse_u32(args[0], &os_id)) {
      PageNotifyTarget page;
      bool found = false;
      {
        std::lock_guard<std::mutex> lock(os_notify_index_lock);
        auto it = page_notify_index.find(os_id);
        if (it != page_notify_index.end()) {
          page = it->second;
          found = true;
          if (member == "NotificationClosed") page_notify_index.erase(it);
        }
      }
      if (found) {
        if (member == "ActionInvoked")
          CefPostTask(TID_UI, base::BindOnce(&page_notification_os_event, page.view, page.id, true, os_id));
        else if (member == "NotificationClosed" && os_notify_parse_u32(args[1], &reason))
          CefPostTask(TID_UI, base::BindOnce(&page_notification_os_event, page.view, page.id, false, os_id));
        return;
      }
    }
  }
  if (member == "ActionInvoked") {
    if (args.size() < 2) return;
    uint32_t os_id = 0;
    if (!os_notify_parse_u32(args[0], &os_id)) return;
    std::string action = os_notify_parse_string(args[1]);
    OsNotificationTarget target;
    bool found = false;
    {
      std::lock_guard<std::mutex> lock(os_notify_index_lock);
      auto it = os_notify_index.find(os_id);
      if (it != os_notify_index.end()) { target = it->second; found = true; }
    }
    if (!found) return;
    bool is_button = false;
    int index = 0;
    if (action.rfind("btn", 0) == 0) {
      is_button = true;
      index = atoi(action.c_str() + 3);
    } else if (action != "default") {
      is_button = true;
      index = 0;
    }
    CefPostTask(TID_UI, base::BindOnce(&os_notify_clicked_ui, target.runtime_key,
                                       target.notification_id, index, is_button));
    return;
  }
  if (member == "NotificationClosed") {
    if (args.size() < 2) return;
    uint32_t os_id = 0, reason = 0;
    if (!os_notify_parse_u32(args[0], &os_id) || !os_notify_parse_u32(args[1], &reason)) return;
    OsNotificationTarget target;
    bool found = false;
    {
      std::lock_guard<std::mutex> lock(os_notify_index_lock);
      auto it = os_notify_index.find(os_id);
      if (it != os_notify_index.end()) {
        target = it->second;
        os_notify_index.erase(it);
        found = true;
      }
    }
    if (!found) return;
    bool by_user = reason == 2;
    CefPostTask(TID_UI, base::BindOnce(&os_notify_closed_ui, target.runtime_key,
                                       target.notification_id, by_user, os_id));
  }
}

static pid_t os_notify_monitor_pid = 0;

static void os_notify_monitor_thread() {
  int pipefd[2];
  if (pipe(pipefd) != 0) return;
  pid_t pid = fork();
  if (pid == 0) {
    close(pipefd[0]);
    if (dup2(pipefd[1], STDOUT_FILENO) < 0) _exit(126);
    if (pipefd[1] != STDOUT_FILENO) close(pipefd[1]);
    int in = open("/dev/null", O_RDONLY);
    if (in >= 0) { dup2(in, STDIN_FILENO); if (in != STDIN_FILENO) close(in); }
    int err = open("/dev/null", O_WRONLY);
    if (err >= 0) { dup2(err, STDERR_FILENO); if (err != STDERR_FILENO) close(err); }
    for (int fd = 3; fd < 1024; fd++) close(fd);
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    execlp("stdbuf", "stdbuf", "-oL", "dbus-monitor", "--session",
           "type='signal',interface='org.freedesktop.Notifications'", (char*)nullptr);
    _exit(127);
  }
  close(pipefd[1]);
  if (pid < 0) { close(pipefd[0]); return; }
  {
    std::lock_guard<std::mutex> lock(os_notify_index_lock);
    os_notify_monitor_pid = pid;
  }
  FILE* f = fdopen(pipefd[0], "r");
  if (!f) { close(pipefd[0]); return; }
  char buf[4096];
  std::string member;
  std::vector<std::string> args;
  auto trim = [](std::string value) {
    while (!value.empty() && (value.back() == '\n' || value.back() == '\r' ||
                              value.back() == ' ' || value.back() == '\t')) value.pop_back();
    size_t start = 0;
    while (start < value.size() && (value[start] == ' ' || value[start] == '\t')) start++;
    return value.substr(start);
  };
  while (fgets(buf, sizeof(buf), f)) {
    std::string line = trim(buf);
    if (line.rfind("signal ", 0) == 0 || line.rfind("method ", 0) == 0) {
      if (!member.empty()) {
        os_notify_handle_signal(member, args);
        member.clear();
        args.clear();
      }
      size_t pos = line.find("member=");
      if (pos != std::string::npos) member = trim(line.substr(pos + 7));
      continue;
    }
    if ((member == "ActionInvoked" || member == "NotificationClosed") && !line.empty()) {
      args.push_back(line);
      // both carry two values: handled now, not when the next message happens to come
      if (args.size() == 2) {
        os_notify_handle_signal(member, args);
        member.clear();
        args.clear();
      }
    }
  }
  if (!member.empty()) os_notify_handle_signal(member, args);
  fclose(f);
  int status = 0;
  waitpid(pid, &status, 0);
  {
    std::lock_guard<std::mutex> lock(os_notify_index_lock);
    if (os_notify_monitor_pid == pid) os_notify_monitor_pid = 0;
  }
}

static void os_notify_stop_monitor() {
  pid_t pid = 0;
  {
    std::lock_guard<std::mutex> lock(os_notify_index_lock);
    pid = os_notify_monitor_pid;
    os_notify_monitor_pid = 0;
  }
  if (pid > 0) kill(pid, SIGTERM);
}

static void os_notify_ensure_monitor() {
  bool expected = false;
  if (!os_notify_monitor_started.compare_exchange_strong(expected, true)) return;
  std::thread(os_notify_monitor_thread).detach();
}

static uint32_t os_notification_show(const std::string& app_name, uint32_t replace_id, const std::string& icon,
                                     const std::string& title, const std::string& message,
                                     const std::string& actions_literal, int timeout_ms);
static void os_notification_close(uint32_t os_id);

static void page_notification_event(View* v, const std::string& id, const char* type) {
  auto it = v->notifications.find(id);
  if (it == v->notifications.end()) return;
  run_in_frame(v, it->second.frame, "window.__wv2_notify_event && window.__wv2_notify_event(" + json_quote(id) + "," +
                                        json_quote(type) + ")");
  if (!strcmp(type, "close")) v->notifications.erase(it);
}

// The page's notification closed, on the desktop or by the page (by_desktop false)
static void page_notification_close(View* v, const std::string& id, bool by_desktop) {
  auto it = v->notifications.find(id);
  if (it == v->notifications.end()) return;
  uint32_t os_id = it->second.os_id;
  if (os_id && !by_desktop) {
    {
      std::lock_guard<std::mutex> lock(os_notify_index_lock);
      page_notify_index.erase(os_id);
    }
    os_notification_close(os_id);
  }
  page_notification_event(v, id, "close");
}

static void page_notification_os_event(uint32_t view_id, std::string id, bool clicked, uint32_t os_id) {
  auto vit = views.find(view_id);
  if (vit == views.end() || !vit->second) return;
  View* v = vit->second;
  auto it = v->notifications.find(id);
  if (it == v->notifications.end() || it->second.os_id != os_id) return;
  if (clicked) {
    page_notification_event(v, id, "click");
    return;
  }
  it->second.os_id = 0;
  page_notification_event(v, id, "close");
}

// The application did not handle the notification: show it on the desktop
static void page_notification_show_os(View* v, const std::string& id) {
  auto it = v->notifications.find(id);
  if (it == v->notifications.end()) return;
  PageNotification& pn = it->second;
  uint32_t replace = 0;
  if (!pn.tag.empty()) {
    for (auto& other : v->notifications) {
      if (other.first == id || other.second.tag != pn.tag || other.second.origin != pn.origin || !other.second.os_id)
        continue;
      replace = other.second.os_id;
      other.second.os_id = 0;
      std::string old = other.first;
      {
        std::lock_guard<std::mutex> lock(os_notify_index_lock);
        page_notify_index.erase(replace);
      }
      page_notification_event(v, old, "close");
      break;
    }
  }
  it = v->notifications.find(id);
  if (it == v->notifications.end()) return;
  os_notify_ensure_monitor();
  std::string origin = it->second.origin;
  size_t scheme = origin.find("://");
  std::string host = scheme == std::string::npos ? origin : origin.substr(scheme + 3);
  std::string body = it->second.body.empty() ? host : it->second.body + "\n" + host;
  uint32_t os_id = os_notification_show("Web notification", replace, "", it->second.title, body,
                                        "['default', 'Open']", it->second.require_interaction ? 0 : -1);
  it->second.os_id = os_id;
  if (os_id) {
    std::lock_guard<std::mutex> lock(os_notify_index_lock);
    page_notify_index[os_id] = PageNotifyTarget{v->id, id};
  }
  page_notification_event(v, id, "show");
}

static std::string gvariant_quote(const std::string& value) {
  std::string out = "'";
  for (char c : value) {
    if (c == '\\' || c == '\'') out += '\\';
    out += c;
  }
  out += "'";
  return out;
}

static uint32_t os_notification_show(const std::string& app_name, uint32_t replace_id,
                                     const std::string& icon, const std::string& title,
                                     const std::string& message,
                                     const std::string& actions_literal, int timeout_ms) {
  std::string cmd = "gdbus call --session --dest org.freedesktop.Notifications "
                    "--object-path /org/freedesktop/Notifications "
                    "--method org.freedesktop.Notifications.Notify -- " +
                    os_shell_quote(app_name) + " " + std::to_string(replace_id) + " " +
                    os_shell_quote(icon.empty() ? "dialog-information" : icon) + " " + os_shell_quote(title) + " " +
                    os_shell_quote(message) + " " + os_shell_quote(actions_literal) + " " +
                    os_shell_quote("{'urgency': <byte 1>}") + " " + std::to_string(timeout_ms);
  std::string out;
  uint32_t os_id = 0;
  if (os_run_capture(cmd, &out)) {
    size_t pos = out.find("uint32");
    if (pos != std::string::npos) {
      pos += 6;
      while (pos < out.size() && (out[pos] == ' ' || out[pos] == '\t')) pos++;
      os_id = static_cast<uint32_t>(strtoul(out.c_str() + pos, nullptr, 10));
    }
  }
  if (!os_id) {
    // Fallback for sessions with libnotify but no gdbus.
    std::string fallback = "notify-send --app-name=" + os_shell_quote(app_name) + " --expire-time=" +
                           std::to_string(timeout_ms) + " " + os_shell_quote(title) + " " +
                           os_shell_quote(message);
    std::string ignored;
    os_run_capture(fallback + " >/dev/null 2>&1", &ignored);
  }
  return os_id;
}

static void os_notification_close(uint32_t os_id) {
  if (!os_id) return;
  std::string cmd = "gdbus call --session --dest org.freedesktop.Notifications "
                    "--object-path /org/freedesktop/Notifications "
                    "--method org.freedesktop.Notifications.CloseNotification " +
                    std::to_string(os_id);
  std::string ignored;
  os_run_capture(cmd + " >/dev/null 2>&1", &ignored);
}

static void extension_notification_show_os(ExtensionRuntime* rt, const std::string& id,
                                           const std::string& options_json, bool replacing) {
  if (!rt) return;
  CefRefPtr<CefDictionaryValue> opts;
  CefRefPtr<CefValue> parsed = CefParseJSON(options_json, JSON_PARSER_RFC);
  if (parsed && parsed->GetType() == VTYPE_DICTIONARY) opts = parsed->GetDictionary();
  std::string title, message, icon_path;
  int timeout_ms = 4000;
  std::string actions_literal = "['default','Open']";
  if (opts) {
    title = opts->GetString("title").ToString();
    message = opts->GetString("message").ToString();
    if (opts->HasKey("iconUrl")) {
      std::string raw_icon = opts->GetString("iconUrl").ToString();
      if (raw_icon.rfind("data:", 0) == 0) {
        size_t comma = raw_icon.find(',');
        if (comma != std::string::npos && raw_icon.find(";base64", 0) < comma) {
          CefRefPtr<CefBinaryValue> decoded = CefBase64Decode(raw_icon.substr(comma + 1));
          if (decoded && decoded->GetSize() > 0) {
            std::string bytes(decoded->GetSize(), '\0');
            decoded->GetData(&bytes[0], bytes.size(), 0);
            std::string dir = g_profile_root + "/" + safe_profile_dir(rt->profile_name) + "/Extensions";
            make_dirs(dir);
            icon_path = dir + "/notification-icon-" + id + ".bin";
            FILE* f = fopen(icon_path.c_str(), "wb");
            if (f) { fwrite(bytes.data(), 1, bytes.size(), f); fclose(f); rt->notification_icon_temp[id] = icon_path; }
            else icon_path.clear();
          }
        }
      } else if (!raw_icon.empty()) {
        std::string rel = raw_icon;
        const std::string ext_prefix = "chrome-extension://" + rt->id + "/";
        const std::string int_prefix = "wv2-extension://" + rt->id + "/";
        if (rel.rfind(ext_prefix, 0) == 0) rel = rel.substr(ext_prefix.size());
        else if (rel.rfind(int_prefix, 0) == 0) rel = rel.substr(int_prefix.size());
        else if (rel.find("://") != std::string::npos) rel.clear();
        std::string file = extension_asset_path(rt, rel);
        if (!file.empty()) {
          FILE* f = fopen(file.c_str(), "rb");
          if (f) { fclose(f); icon_path = file; }
        }
      }
      hlog("notification_icon id=%s source=%s path=%s", id.c_str(), raw_icon.c_str(), icon_path.c_str());
    }
    if (opts->HasKey("requireInteraction") && opts->GetBool("requireInteraction")) timeout_ms = 30000;
    if (opts->HasKey("silent") && opts->GetBool("silent")) timeout_ms = 1500;
    if (opts->HasKey("buttons")) {
      CefRefPtr<CefValue> bv = opts->GetValue("buttons");
      if (bv && bv->GetType() == VTYPE_LIST) {
        CefRefPtr<CefListValue> bl = bv->GetList();
        std::string arr = "['default','Open'";
        if (bl) for (size_t i = 0; i < bl->GetSize(); i++) {
          CefRefPtr<CefValue> iv = bl->GetValue(i);
          std::string label = "Button";
          if (iv && iv->GetType() == VTYPE_DICTIONARY) {
            CefRefPtr<CefDictionaryValue> bd = iv->GetDictionary();
            if (bd) {
              std::string t = bd->GetString("title").ToString();
              if (!t.empty()) label = t;
            }
          }
          arr += "," + gvariant_quote("btn" + std::to_string(i)) + "," + gvariant_quote(label);
        }
        arr += "]";
        actions_literal = arr;
      }
    }
  }
  uint32_t replace_id = 0;
  if (replacing) {
    auto it = rt->notification_os_ids.find(id);
    if (it != rt->notification_os_ids.end()) replace_id = it->second;
  }
  uint32_t os_id = os_notification_show("WebView2", replace_id, icon_path, title, message,
                                        actions_literal, timeout_ms);
  if (os_id) {
    rt->notification_os_ids[id] = os_id;
    {
      std::lock_guard<std::mutex> lock(os_notify_index_lock);
      if (replace_id && replace_id != os_id) os_notify_index.erase(replace_id);
      os_notify_index[os_id] = {rt->key, id};
    }
    os_notify_ensure_monitor();
    hlog("notification_os_shown id=%s os_id=%u title=%s", id.c_str(), os_id, title.c_str());
  } else {
    hlog("notification_os_unavailable id=%s title=%s", id.c_str(), title.c_str());
  }
}

static void extension_notification_clear_os(ExtensionRuntime* rt, const std::string& id) {
  if (!rt) return;
  auto temp_it = rt->notification_icon_temp.find(id);
  if (temp_it != rt->notification_icon_temp.end()) {
    unlink(temp_it->second.c_str());
    rt->notification_icon_temp.erase(temp_it);
  }
  auto it = rt->notification_os_ids.find(id);
  if (it == rt->notification_os_ids.end()) return;
  uint32_t os_id = it->second;
  rt->notification_os_ids.erase(it);
  os_notification_close(os_id);
  hlog("notification_os_closed id=%s os_id=%u", id.c_str(), os_id);
}

static void extension_close_all_os_notifications(ExtensionRuntime* rt) {
  if (!rt) return;
  for (auto& kv : rt->notification_icon_temp) unlink(kv.second.c_str());
  rt->notification_icon_temp.clear();
  while (!rt->notification_os_ids.empty()) {
    auto it = rt->notification_os_ids.begin();
    std::string id = it->first;
    uint32_t os_id = it->second;
    rt->notification_os_ids.erase(it);
    os_notification_close(os_id);
    hlog("notification_os_closed id=%s os_id=%u", id.c_str(), os_id);
  }
}

static void extension_notifications_op(bool from_background, const std::string& runtime_key,
                                       uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  uint32_t req = static_cast<uint32_t>(d->GetInt("req"));
  std::string op = d->GetString("op").ToString();
  std::string ext_id = d->GetString("ext").ToString();
  std::string key = runtime_key;
  ExtensionRuntime* rt = nullptr;
  if (from_background) {
    auto it = extension_runtimes.find(key);
    if (it != extension_runtimes.end()) rt = it->second.get();
    if (rt) ext_id = rt->id;
  } else {
    auto vit = views.find(view_id);
    if (vit != views.end() && vit->second) {
      key = extension_runtime_key(vit->second, ext_id);
      auto it = extension_runtimes.find(key);
      if (it != extension_runtimes.end()) rt = it->second.get();
    }
  }
  auto respond = [&](bool ok, const std::string& value) {
    extension_resolve_context(from_background, key, view_id, frame_id, req, ok, value);
  };
  if (!rt) { respond(false, "undefined"); return; }
  if (!extension_has_permission(rt, "notifications")) {
    extension_reject_context(from_background, key, view_id, frame_id, req, "notifications permission required");
    return;
  }
  std::string id = d->GetString("id").ToString();
  if (op == "create") {
    if (id.empty()) id = "wv2-note-" + std::to_string(req);
    std::string options = "{}";
    if (d->HasKey("options")) {
      CefRefPtr<CefValue> ov = d->GetValue("options");
      if (ov) options = CefWriteJSON(ov, JSON_WRITER_DEFAULT).ToString();
    }
    bool replacing = rt->notifications.count(id) > 0;
    rt->notifications[id] = options;
    extension_notification_show_os(rt, id, options, replacing);
    respond(true, json_quote(id));
    return;
  }
  if (op == "update") {
    auto it = rt->notifications.find(id);
    if (it == rt->notifications.end()) { respond(true, "false"); return; }
    if (d->HasKey("options")) {
      CefRefPtr<CefValue> over = d->GetValue("options");
      CefRefPtr<CefDictionaryValue> merged;
      CefRefPtr<CefValue> oldv = CefParseJSON(it->second, JSON_PARSER_RFC);
      if (oldv && oldv->GetType() == VTYPE_DICTIONARY) merged = oldv->GetDictionary();
      if (!merged) merged = CefDictionaryValue::Create();
      if (over && over->GetType() == VTYPE_DICTIONARY) {
        CefRefPtr<CefDictionaryValue> od = over->GetDictionary();
        if (od) {
          CefDictionaryValue::KeyList keys;
          od->GetKeys(keys);
          for (const auto& k : keys) merged->SetValue(k, od->GetValue(k));
        }
      }
      CefRefPtr<CefValue> wrapped = CefValue::Create();
      wrapped->SetDictionary(merged);
      it->second = CefWriteJSON(wrapped, JSON_WRITER_DEFAULT).ToString();
    }
    extension_notification_show_os(rt, id, it->second, true);
    respond(true, "true");
    return;
  }
  if (op == "clear") {
    bool removed = rt->notifications.erase(id) > 0;
    extension_notification_clear_os(rt, id);
    respond(true, removed ? "true" : "false");
    return;
  }
  if (op == "getAll") {
    std::string out = "{";
    bool first = true;
    for (const auto& kv : rt->notifications) {
      if (!first) out += ",";
      first = false;
      out += json_quote(kv.first) + ":" + (kv.second.empty() ? "{}" : kv.second);
    }
    out += "}";
    respond(true, out);
    return;
  }
  if (op == "getPermissionLevel") {
    respond(true, json_quote("granted"));
    return;
  }
  respond(false, "undefined");
}

static void extension_context_menus_op(bool from_background, const std::string& runtime_key,
                                       uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  uint32_t req = static_cast<uint32_t>(d->GetInt("req"));
  std::string op = d->GetString("op").ToString();
  std::string ext_id = d->GetString("ext").ToString();
  std::string key = runtime_key;
  ExtensionRuntime* rt = nullptr;
  if (from_background) {
    auto it = extension_runtimes.find(key);
    if (it != extension_runtimes.end()) rt = it->second.get();
    if (rt) ext_id = rt->id;
  } else {
    auto vit = views.find(view_id);
    if (vit != views.end() && vit->second) {
      key = extension_runtime_key(vit->second, ext_id);
      auto it = extension_runtimes.find(key);
      if (it != extension_runtimes.end()) rt = it->second.get();
    }
  }
  auto respond = [&](bool ok, const std::string& value) {
    extension_resolve_context(from_background, key, view_id, frame_id, req, ok, value);
  };
  if (!rt) { respond(false, "undefined"); return; }
  if (!extension_has_permission(rt, "contextMenus")) {
    extension_reject_context(from_background, key, view_id, frame_id, req, "contextMenus permission required");
    return;
  }
  if (op == "create") {
    CefRefPtr<CefDictionaryValue> props;
    if (d->HasKey("props")) {
      CefRefPtr<CefValue> pv = d->GetValue("props");
      if (pv && pv->GetType() == VTYPE_DICTIONARY) props = pv->GetDictionary();
    }
    std::string id;
    if (props && props->HasKey("id")) {
      CefRefPtr<CefValue> iv = props->GetValue("id");
      if (iv) {
        if (iv->GetType() == VTYPE_STRING) id = iv->GetString().ToString();
        else if (iv->GetType() == VTYPE_INT) id = std::to_string(iv->GetInt());
      }
    }
    if (id.empty()) id = std::to_string(rt->next_context_menu_id++);
    std::string raw = "{}";
    if (d->HasKey("props")) {
      CefRefPtr<CefValue> pv = d->GetValue("props");
      if (pv) raw = CefWriteJSON(pv, JSON_WRITER_DEFAULT).ToString();
    }
    rt->context_menus[id] = raw;
    respond(true, json_quote(id));
    return;
  }
  std::string id = d->GetString("id").ToString();
  if (op == "update") {
    auto it = rt->context_menus.find(id);
    if (it == rt->context_menus.end()) { respond(false, "undefined"); return; }
    CefRefPtr<CefValue> oldv = CefParseJSON(it->second, JSON_PARSER_RFC);
    CefRefPtr<CefDictionaryValue> merged = oldv && oldv->GetType() == VTYPE_DICTIONARY
        ? oldv->GetDictionary() : CefDictionaryValue::Create();
    if (d->HasKey("props")) {
      CefRefPtr<CefValue> pv = d->GetValue("props");
      if (pv && pv->GetType() == VTYPE_DICTIONARY) {
        CefRefPtr<CefDictionaryValue> pd = pv->GetDictionary();
        if (pd) {
          CefDictionaryValue::KeyList keys;
          pd->GetKeys(keys);
          for (const auto& k : keys) merged->SetValue(k, pd->GetValue(k));
        }
      }
    }
    CefRefPtr<CefValue> wrapped = CefValue::Create();
    wrapped->SetDictionary(merged);
    it->second = CefWriteJSON(wrapped, JSON_WRITER_DEFAULT).ToString();
    respond(true, "undefined");
    return;
  }
  if (op == "remove") {
    rt->context_menus.erase(id);
    respond(true, "undefined");
    return;
  }
  if (op == "removeAll") {
    rt->context_menus.clear();
    respond(true, "undefined");
    return;
  }
  respond(false, "undefined");
}

static bool extension_origin_granted(ExtensionRuntime* rt, const std::string& origin) {
  if (!rt || origin.empty()) return false;
  for (const auto& p : rt->host_permissions) {
    if (p == origin) return true;
    if (p == "<all_urls>" || p == "*://*/*" || p == "http://*/*" || p == "https://*/*") {
      if (p == "<all_urls>" || p == "*://*/*") return true;
      if (p == "https://*/*" && origin.rfind("https://", 0) == 0) return true;
      if (p == "http://*/*" && origin.rfind("http://", 0) == 0) return true;
    }
  }
  return false;
}

static void extension_permissions_broadcast(ExtensionRuntime* rt) {
  if (!rt) return;
  std::string perms = "[";
  bool first = true;
  for (const auto& p : rt->permissions) {
    if (!first) perms += ",";
    first = false;
    perms += json_quote(p);
  }
  perms += "]";
  std::string origins = "[";
  first = true;
  for (const auto& o : rt->host_permissions) {
    if (!first) origins += ",";
    first = false;
    origins += json_quote(o);
  }
  origins += "]";
  extension_update_grant_cache(rt);
  std::string js = "window.__wv2_ext_permissions_changed && window.__wv2_ext_permissions_changed(" +
                   json_quote(rt->id) + "," + perms + "," + origins + ");";
  if (rt->background_browser && rt->background_ready) extension_eval_background(rt->key, js);
  for (uint32_t vid : rt->enabled_views) {
    auto vit = views.find(vid);
    if (vit == views.end() || !vit->second) continue;
    for (const auto& fr : extension_view_frames(vit->second)) extension_run_in_frame(vit->second, fr.first, rt->id, js);
  }
}

static void extension_permissions_op(bool from_background, const std::string& runtime_key,
                                     uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  uint32_t req = static_cast<uint32_t>(d->GetInt("req"));
  std::string op = d->GetString("op").ToString();
  std::string ext_id = d->GetString("ext").ToString();
  std::string key = runtime_key;
  ExtensionRuntime* rt = nullptr;
  if (from_background) {
    auto it = extension_runtimes.find(key);
    if (it != extension_runtimes.end()) rt = it->second.get();
    if (rt) ext_id = rt->id;
  } else {
    auto vit = views.find(view_id);
    if (vit != views.end() && vit->second) {
      key = extension_runtime_key(vit->second, ext_id);
      auto it = extension_runtimes.find(key);
      if (it != extension_runtimes.end()) rt = it->second.get();
    }
  }
  auto respond = [&](bool ok, const std::string& value) {
    extension_resolve_context(from_background, key, view_id, frame_id, req, ok, value);
  };
  auto reject = [&](const std::string& error) {
    extension_reject_context(from_background, key, view_id, frame_id, req, error);
  };
  if (!rt) { reject("no extension runtime"); return; }
  CefRefPtr<CefDictionaryValue> perms;
  if (d->HasKey("perms")) {
    CefRefPtr<CefValue> pv = d->GetValue("perms");
    if (pv && pv->GetType() == VTYPE_DICTIONARY) perms = pv->GetDictionary();
  }
  auto read_list = [&](const char* field) -> std::vector<std::string> {
    std::vector<std::string> out;
    if (!perms || !perms->HasKey(field)) return out;
    CefRefPtr<CefValue> lv = perms->GetValue(field);
    if (!lv || lv->GetType() != VTYPE_LIST) return out;
    CefRefPtr<CefListValue> list = lv->GetList();
    if (!list) return out;
    for (size_t i = 0; i < list->GetSize(); i++) {
      CefRefPtr<CefValue> iv = list->GetValue(i);
      if (iv && iv->GetType() == VTYPE_STRING) out.push_back(iv->GetString().ToString());
    }
    return out;
  };
  std::vector<std::string> req_perms = read_list("permissions");
  std::vector<std::string> req_origins = read_list("origins");
  if (op == "contains") {
    bool ok = true;
    for (const auto& p : req_perms) if (!rt->permissions.count(p)) { ok = false; break; }
    for (const auto& o : req_origins) if (!extension_origin_granted(rt, o)) { ok = false; break; }
    respond(true, ok ? "true" : "false");
    return;
  }
  if (op == "getAll") {
    std::string out = "{\"permissions\":[";
    bool first = true;
    for (const auto& p : rt->permissions) {
      if (!first) out += ",";
      first = false;
      out += json_quote(p);
    }
    out += "],\"origins\":[";
    first = true;
    for (const auto& o : rt->host_permissions) {
      if (!first) out += ",";
      first = false;
      out += json_quote(o);
    }
    out += "]}";
    respond(true, out);
    return;
  }
  if (op == "request") {
    if (from_background) {
      reject("This function must be called during a user gesture.");
      return;
    }
    auto requester_it = views.find(view_id);
    View* requester = requester_it == views.end() ? nullptr : requester_it->second;
    if (!requester || !extension_view_recent_gesture(requester, frame_id, 5000)) {
      reject("This function must be called during a user gesture.");
      return;
    }
    for (const auto& p : req_perms) {
      if (!rt->permissions.count(p) && !rt->optional_permissions.count(p)) {
        reject("Not in optional_permissions: " + p);
        return;
      }
    }
    for (const auto& o : req_origins) {
      if (extension_origin_granted(rt, o)) continue;
      bool declared = false;
      for (const auto& opatern : rt->optional_host_permissions) {
        if (opatern == o) { declared = true; break; }
      }
      if (!declared) {
        reject("Not in optional_host_permissions: " + o);
        return;
      }
    }
    // Explicit application prompt/deny path: surface the optional-permission
    // request through WebView2's PermissionRequested event (kind unknown with
    // the extension origin URI). Default handling (no handler) denies.
    bool allowed = false;
    Msg reply;
    if (request_sync(make_msg(WV2_PERMISSION_REQUEST, view_id, 0,
            {std::to_string(0), "chrome-extension://" + rt->id + "/", "1",
             std::to_string(frame_id), "1"}), &reply, 60000)) {  // 1: the browser stands still
      allowed = reply.num(0) == 1;
    }
    hlog("permissions_request_prompt ext=%s view=%u frame=%u allowed=%d", rt->id.c_str(),
         view_id, frame_id, allowed ? 1 : 0);
    if (!allowed) {
      respond(true, "false");
      return;
    }
    for (const auto& p : req_perms) rt->permissions.insert(p);
    for (const auto& o : req_origins)
      if (!extension_origin_granted(rt, o)) rt->host_permissions.push_back(o);
    extension_save_permissions(rt);
    extension_permissions_broadcast(rt);
    respond(true, "true");
    return;
  }
  if (op == "remove") {
    bool changed = false;
    for (const auto& p : req_perms) {
      if (rt->optional_permissions.count(p) && rt->permissions.erase(p)) changed = true;
    }
    for (const auto& o : req_origins) {
      bool optional = false;
      for (const auto& opatern : rt->optional_host_permissions)
        if (opatern == o) { optional = true; break; }
      if (!optional) continue;
      auto it = std::find(rt->host_permissions.begin(), rt->host_permissions.end(), o);
      if (it != rt->host_permissions.end()) {
        rt->host_permissions.erase(it);
        changed = true;
      }
    }
    if (changed) {
      extension_save_permissions(rt);
      extension_permissions_broadcast(rt);
    }
    respond(true, changed ? "true" : "false");
    return;
  }
  respond(false, "undefined");
}

static std::string extension_manifest_icon_value(CefRefPtr<CefValue> value) {
  if (!value) return "";
  if (value->GetType() == VTYPE_STRING) return value->GetString().ToString();
  if (value->GetType() == VTYPE_DICTIONARY) {
    CefRefPtr<CefDictionaryValue> dict = value->GetDictionary();
    if (!dict) return "";
    if (dict->HasKey("16")) return extension_manifest_icon_value(dict->GetValue("16"));
    CefDictionaryValue::KeyList keys;
    dict->GetKeys(keys);
    for (const auto& k : keys) {
      std::string path = extension_manifest_icon_value(dict->GetValue(k));
      if (!path.empty()) return path;
    }
  }
  return "";
}

static void extension_action_rebuild_all(ExtensionRuntime* rt) {
  if (!rt) return;
  for (uint32_t vid : rt->views) {
    auto vit = views.find(vid);
    if (vit != views.end() && vit->second && !vit->second->hidden_extension_tab)
      action_ui_rebuild_view(vid);
  }
}

static void extension_action_op(bool from_background, const std::string& runtime_key,
                                uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  uint32_t req = static_cast<uint32_t>(d->GetInt("req"));
  std::string op = d->GetString("op").ToString();
  std::string ext_id = d->GetString("ext").ToString();
  std::string key = runtime_key;
  ExtensionRuntime* rt = nullptr;
  if (from_background) {
    auto it = extension_runtimes.find(key);
    if (it != extension_runtimes.end()) rt = it->second.get();
    if (rt) ext_id = rt->id;
  } else {
    auto vit = views.find(view_id);
    if (vit != views.end() && vit->second) {
      key = extension_runtime_key(vit->second, ext_id);
      auto it = extension_runtimes.find(key);
      if (it != extension_runtimes.end()) rt = it->second.get();
    }
  }
  auto respond = [&](bool ok, const std::string& value) {
    extension_resolve_context(from_background, key, view_id, frame_id, req, ok, value);
  };
  auto reject = [&](const std::string& error) {
    extension_reject_context(from_background, key, view_id, frame_id, req, error);
  };
  if (!rt) { respond(false, "undefined"); return; }
  if (!rt->has_action) {
    reject("action API requires manifest action");
    return;
  }
  CefRefPtr<CefDictionaryValue> details;
  if (d->HasKey("details")) {
    CefRefPtr<CefValue> dv = d->GetValue("details");
    if (dv && dv->GetType() == VTYPE_DICTIONARY) details = dv->GetDictionary();
  }
  bool has_tab = false;
  int64_t tab_num = 0;
  if (details && details->HasKey("tabId")) {
    CefRefPtr<CefValue> tv = details->GetValue("tabId");
    if (tv && tv->GetType() == VTYPE_INT) {
      has_tab = true;
      tab_num = tv->GetInt();
    } else if (tv && tv->GetType() == VTYPE_DOUBLE) {
      has_tab = true;
      tab_num = static_cast<int64_t>(tv->GetDouble());
    }
  }
  uint32_t tab_id = tab_num > 0 ? static_cast<uint32_t>(tab_num) : 0;
  if (has_tab && (tab_num <= 0 || !extension_action_tab_valid(rt, tab_id))) {
    reject("No tab with id: " + std::to_string(tab_num));
    return;
  }
  auto tab_state = [&](bool create) -> ExtensionActionTabState* {
    return has_tab ? extension_action_tab_state(rt, tab_id, create) : nullptr;
  };
  auto rebuild = [&]() {
    if (has_tab) extension_action_rebuild_tab(rt, tab_id);
    else extension_action_rebuild_all(rt);
  };
  auto popup_url = [&](const std::string& raw) -> std::string {
    std::string popup = raw;
    if (!popup.empty() && popup.find("://") == std::string::npos) {
      while (!popup.empty() && popup[0] == '/') popup.erase(0, 1);
      popup = "chrome-extension://" + rt->id + "/" + popup;
    }
    return popup;
  };
  if (op == "setTitle") {
    std::string title = details ? details->GetString("title").ToString() : "";
    if (has_tab) {
      ExtensionActionTabState* ts = tab_state(true);
      ts->title = title;
      ts->has_title = true;
    } else {
      rt->action_title_override = title;
      rt->action_has_title_override = true;
    }
    rebuild();
    respond(true, "undefined");
    return;
  }
  if (op == "getTitle") {
    respond(true, json_quote(extension_action_effective_title(rt, tab_id)));
    return;
  }
  if (op == "setPopup") {
    std::string popup = details ? details->GetString("popup").ToString() : "";
    if (has_tab) {
      ExtensionActionTabState* ts = tab_state(true);
      ts->popup = popup;
      ts->has_popup = true;
    } else {
      rt->action_popup_override = popup;
      rt->action_has_popup_override = true;
    }
    rebuild();
    respond(true, "undefined");
    return;
  }
  if (op == "getPopup") {
    respond(true, json_quote(popup_url(extension_action_effective_popup(rt, tab_id))));
    return;
  }
  if (op == "setBadgeText") {
    std::string text = details ? details->GetString("text").ToString() : "";
    if (has_tab) {
      ExtensionActionTabState* ts = tab_state(true);
      ts->badge_text = text;
      ts->has_badge_text = true;
    } else {
      rt->action_badge_text = text;
    }
    rebuild();
    respond(true, "undefined");
    return;
  }
  if (op == "getBadgeText") {
    respond(true, json_quote(extension_action_effective_badge_text(rt, tab_id)));
    return;
  }
  if (op == "setIcon") {
    std::string path;
    if (details && details->HasKey("path"))
      path = extension_manifest_icon_value(details->GetValue("path"));
    if (has_tab) {
      ExtensionActionTabState* ts = tab_state(true);
      ts->icon_path = path;
      ts->has_icon = true;
    } else {
      rt->action_icon_path = path;
      rt->action_has_icon_override = true;
      rt->action_has_icon = !path.empty();
    }
    rebuild();
    respond(true, "undefined");
    return;
  }
  if (op == "setBadgeBackgroundColor") {
    std::string value = "[]";
    if (details && details->HasKey("color")) {
      CefRefPtr<CefValue> cv = details->GetValue("color");
      if (cv) {
        if (cv->GetType() == VTYPE_STRING) {
          std::string color = cv->GetString().ToString();
          unsigned int r = 0, g = 0, b = 0;
          if (sscanf(color.c_str(), "#%02x%02x%02x", &r, &g, &b) == 3)
            value = "[" + std::to_string(r) + "," + std::to_string(g) + "," + std::to_string(b) + ",255]";
        } else if (cv->GetType() == VTYPE_LIST) {
          value = CefWriteJSON(cv, JSON_WRITER_DEFAULT).ToString();
        }
      }
    }
    if (has_tab) {
      ExtensionActionTabState* ts = tab_state(true);
      ts->badge_color = value;
      ts->has_badge_color = true;
    } else {
      rt->action_badge_color = value;
    }
    rebuild();
    respond(true, "undefined");
    return;
  }
  if (op == "getBadgeBackgroundColor") {
    respond(true, extension_action_effective_badge_color(rt, tab_id));
    return;
  }
  if (op == "enable" || op == "disable") {
    if (has_tab) {
      ExtensionActionTabState* ts = tab_state(true);
      ts->enabled = op == "enable";
      ts->has_enabled = true;
    } else {
      rt->action_enabled = op == "enable";
    }
    rebuild();
    respond(true, "undefined");
    return;
  }
  if (op == "isEnabled") {
    respond(true, extension_action_effective_enabled(rt, tab_id) ? "true" : "false");
    return;
  }
  respond(false, "undefined");
}

static CefRefPtr<CefDictionaryValue> extension_storage_get_result(CefRefPtr<CefDictionaryValue> area,
                                                                  CefRefPtr<CefValue> keys) {
  CefRefPtr<CefDictionaryValue> result = CefDictionaryValue::Create();
  if (!area) return result;
  if (!keys || keys->GetType() == VTYPE_NULL) {
    CefDictionaryValue::KeyList list;
    area->GetKeys(list);
    for (const auto& k : list) {
      CefRefPtr<CefValue> v = area->GetValue(k);
      if (v) result->SetValue(k, v->Copy());
    }
    return result;
  }
  if (keys->GetType() == VTYPE_STRING) {
    std::string k = keys->GetString();
    if (area->HasKey(k)) {
      CefRefPtr<CefValue> v = area->GetValue(k);
      if (v) result->SetValue(k, v->Copy());
    }
  } else if (keys->GetType() == VTYPE_LIST) {
    CefRefPtr<CefListValue> list = keys->GetList();
    if (list) {
      for (size_t i = 0; i < list->GetSize(); i++) {
        CefRefPtr<CefValue> item = list->GetValue(i);
        if (!item || item->GetType() != VTYPE_STRING) continue;
        std::string k = item->GetString();
        if (area->HasKey(k)) {
          CefRefPtr<CefValue> v = area->GetValue(k);
          if (v) result->SetValue(k, v->Copy());
        }
      }
    }
  } else if (keys->GetType() == VTYPE_DICTIONARY) {
    CefRefPtr<CefDictionaryValue> defaults = keys->GetDictionary();
    if (defaults) {
      CefDictionaryValue::KeyList list;
      defaults->GetKeys(list);
      for (const auto& k : list) {
        CefRefPtr<CefValue> v = area->HasKey(k) ? area->GetValue(k) : defaults->GetValue(k);
        if (v) result->SetValue(k, v->Copy());
      }
    }
  }
  return result;
}

static void extension_add_change(CefRefPtr<CefDictionaryValue> changes, const std::string& key,
                                 CefRefPtr<CefValue> old_value, bool had_old,
                                 CefRefPtr<CefValue> new_value, bool has_new) {
  CefRefPtr<CefDictionaryValue> change = CefDictionaryValue::Create();
  if (had_old && old_value) change->SetValue("oldValue", old_value->Copy());
  if (has_new && new_value) change->SetValue("newValue", new_value->Copy());
  changes->SetValue(key, extension_value_for_dict(change));
}

static void extension_storage_broadcast(ExtensionRuntime* rt, const std::string& area,
                                        CefRefPtr<CefDictionaryValue> changes) {
  if (!rt || !changes) return;
  std::string changes_json = extension_dict_json(changes);
  std::string js = "window.__wv2_ext_storage_changed && window.__wv2_ext_storage_changed(" +
                   json_quote(rt->id) + "," + json_quote(area) + "," + json_quote(changes_json) + ");";
  if (rt->background_browser && rt->background_ready) extension_eval_background(rt->key, js);
  for (uint32_t vid : rt->enabled_views) {
    auto vit = views.find(vid);
    if (vit == views.end() || !vit->second) continue;
    for (const auto& fr : extension_view_frames(vit->second)) extension_run_in_frame(vit->second, fr.first, rt->id, js);
  }
}

static void extension_storage_request(bool from_background, const std::string& runtime_key,
                                      uint32_t view_id, uint32_t frame_id, CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  uint32_t req = static_cast<uint32_t>(d->GetInt("req"));
  std::string area_name = d->GetString("area").ToString();
  std::string op = d->GetString("op").ToString();
  ExtensionRuntime* rt = nullptr;
  std::string key = runtime_key;
  if (from_background) {
    auto it = extension_runtimes.find(key);
    if (it != extension_runtimes.end()) rt = it->second.get();
  } else {
    auto vit = views.find(view_id);
    if (vit != views.end() && vit->second) {
      std::string ext_id = d->GetString("ext").ToString();
      key = extension_runtime_key(vit->second, ext_id);
      auto it = extension_runtimes.find(key);
      if (it != extension_runtimes.end()) rt = it->second.get();
    }
  }
  auto respond = [&](bool ok, const std::string& value_json, const std::string& error) {
    std::string js = "window.__wv2_ext_storage_result && window.__wv2_ext_storage_result(" +
                     std::to_string(req) + "," + (ok ? "1" : "0") + "," + json_quote(value_json) + "," +
                     json_quote(error) + ");";
    extension_eval_target(from_background, key, view_id, frame_id, js);
  };
  if (!rt) {
    respond(false, "undefined", "no extension runtime");
    return;
  }
  CefRefPtr<CefDictionaryValue> area = extension_storage_area(rt, area_name);
  if (!area) {
    respond(false, "undefined", "unknown storage area");
    return;
  }
  CefRefPtr<CefDictionaryValue> changes = CefDictionaryValue::Create();
  bool changed = false;
  if (op == "get") {
    CefRefPtr<CefValue> keys = d->HasKey("keys") ? d->GetValue("keys") : nullptr;
    CefRefPtr<CefDictionaryValue> result = extension_storage_get_result(area, keys);
    std::string json = extension_dict_json(result);
    respond(true, json, "");
    return;
  }
  if (op == "set") {
    CefRefPtr<CefValue> items_value = d->HasKey("items") ? d->GetValue("items") : nullptr;
    CefRefPtr<CefDictionaryValue> items = (items_value && items_value->GetType() == VTYPE_DICTIONARY)
                                             ? items_value->GetDictionary() : nullptr;
    if (!items) { respond(false, "undefined", "invalid items"); return; }
    CefDictionaryValue::KeyList keys;
    items->GetKeys(keys);
    for (const auto& k : keys) {
      bool had_old = area->HasKey(k);
      CefRefPtr<CefValue> old_value = had_old ? area->GetValue(k) : nullptr;
      CefRefPtr<CefValue> new_value = items->GetValue(k);
      if (!new_value) continue;
      std::string old_json = (had_old && old_value) ? CefWriteJSON(old_value, JSON_WRITER_DEFAULT).ToString() : "";
      std::string new_json = CefWriteJSON(new_value, JSON_WRITER_DEFAULT).ToString();
      if (!had_old || old_json != new_json) {
        area->SetValue(k, new_value->Copy());
        extension_add_change(changes, k, old_value, had_old, new_value, true);
        changed = true;
      }
    }
  } else if (op == "remove") {
    std::vector<std::string> keys;
    CefRefPtr<CefValue> kv = d->HasKey("keys") ? d->GetValue("keys") : nullptr;
    if (kv && kv->GetType() == VTYPE_STRING) keys.push_back(kv->GetString());
    else if (kv && kv->GetType() == VTYPE_LIST) {
      CefRefPtr<CefListValue> list = kv->GetList();
      if (list) for (size_t i = 0; i < list->GetSize(); i++) {
        CefRefPtr<CefValue> item = list->GetValue(i);
        if (item && item->GetType() == VTYPE_STRING) keys.push_back(item->GetString());
      }
    }
    for (const auto& k : keys) {
      if (!area->HasKey(k)) continue;
      CefRefPtr<CefValue> old_value = area->GetValue(k);
      area->Remove(k);
      extension_add_change(changes, k, old_value, true, nullptr, false);
      changed = true;
    }
  } else if (op == "clear") {
    CefDictionaryValue::KeyList keys;
    area->GetKeys(keys);
    for (const auto& k : keys) {
      CefRefPtr<CefValue> old_value = area->GetValue(k);
      extension_add_change(changes, k, old_value, true, nullptr, false);
      changed = true;
    }
    area->Clear();
  } else {
    respond(false, "undefined", "unknown storage operation");
    return;
  }
  if (changed) extension_save_storage(rt);
  hlog("ext_storage_%s key=%s area=%s bg=%d changed=%d", op.c_str(), key.c_str(), area_name.c_str(),
       from_background ? 1 : 0, changed ? 1 : 0);
  respond(true, "undefined", "");
  if (changed) extension_storage_broadcast(rt, area_name, changes);
}

static void extension_handle_background_payload(const std::string& key, const std::string& payload) {
  CefRefPtr<CefValue> parsed = CefParseJSON(payload, JSON_PARSER_RFC);
  if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) return;
  CefRefPtr<CefDictionaryValue> d = parsed->GetDictionary();
  if (!d) return;
  std::string t = d->GetString("t").ToString();
  if (t == "ext_send") extension_send_from_background(key, d);
  else if (t == "ext_response") extension_handle_response(d);
  else if (t == "ext_storage") extension_storage_request(true, key, 0, 0, d);
  else if (t == "ext_tabs_query") extension_tabs_query(true, key, 0, 0, d);
  else if (t == "ext_tabs_send") extension_tabs_send(true, key, 0, 0, d);
  else if (t == "ext_connect") extension_handle_connect(true, key, 0, 0, d);
  else if (t == "ext_port_post") extension_handle_port_post(true, key, 0, 0, d);
  else if (t == "ext_port_disconnect") extension_handle_port_disconnect(true, key, 0, 0, d);
  else if (t == "ext_port_ready") extension_handle_port_ready(true, key, 0, 0, d);
  else if (t == "ext_tabs_op") extension_tabs_op(true, key, 0, 0, d);
  else if (t == "ext_windows_op") extension_windows_op(true, key, 0, 0, d);
  else if (t == "ext_runtime_op") extension_runtime_op(true, key, 0, 0, d);
  else if (t == "ext_exec_script") extension_exec_script(true, key, 0, 0, d);
  else if (t == "ext_dnr") extension_dnr_op(true, key, 0, 0, d);
  else if (t == "ext_alarms") extension_alarms_op(true, key, 0, 0, d);
  else if (t == "ext_notifications") extension_notifications_op(true, key, 0, 0, d);
  else if (t == "ext_context_menus") extension_context_menus_op(true, key, 0, 0, d);
  else if (t == "ext_permissions") extension_permissions_op(true, key, 0, 0, d);
  else if (t == "ext_action") extension_action_op(true, key, 0, 0, d);
  else if (t == "ext_wr_block_decision") extension_webrequest_block_decision(d);
}

static ExtensionRuntime* extension_get_runtime(View* v, const std::string& ext_id, const std::string& path) {
  std::string key = extension_runtime_key(v, ext_id);
  auto it = extension_runtimes.find(key);
  if (it != extension_runtimes.end()) {
    it->second->views.insert(v->id);
    return it->second.get();
  }
  auto rt = std::make_unique<ExtensionRuntime>();
  rt->key = key;
  rt->id = ext_id;
  rt->path = path;
  rt->profile_name = v->profile_name;
  rt->in_private = v->in_private;
  rt->request_context = v->request_context;
  rt->views.insert(v->id);
  rt->manifest_json = read_text_file(path + "/manifest.json");
  if (!rt->manifest_json.empty()) {
    CefRefPtr<CefValue> parsed = CefParseJSON(rt->manifest_json, JSON_PARSER_RFC);
    if (parsed && parsed->GetType() == VTYPE_DICTIONARY) rt->manifest = parsed->GetDictionary();
  }
  extension_manifest_security(rt->manifest_json, &rt->permissions, &rt->host_permissions,
                              &rt->optional_permissions, &rt->optional_host_permissions, &rt->war_rules);
  if (rt->manifest) {
    CefRefPtr<CefDictionaryValue> action = rt->manifest->GetDictionary("action");
    if (action) {
      rt->has_action = true;
      rt->action_popup = action->GetString("default_popup").ToString();
      rt->action_title = action->GetString("default_title").ToString();
      if (rt->action_title.empty()) rt->action_title = rt->manifest->GetString("name").ToString();
      if (rt->action_title.empty()) rt->action_title = ext_id;
      if (action->HasKey("default_icon")) {
        rt->action_icon_path = extension_manifest_icon_value(action->GetValue("default_icon"));
        rt->action_has_icon = !rt->action_icon_path.empty();
      }
    }
  }
  extension_load_storage(rt.get());
  extension_load_permissions(rt.get());
  extension_update_grant_cache(rt.get());
  extension_load_dnr(rt.get());
  extension_register_root(ext_id, path, rt->manifest_json);
  ExtensionRuntime* ptr = rt.get();
  extension_runtimes[key] = std::move(rt);
  return ptr;
}

static void extension_hidden_tab_forget(uint32_t tab_id) {
  set_hidden_extension_view_id(tab_id, false);
  auto vit = extension_virtual_tabs.find(tab_id);
  if (vit == extension_virtual_tabs.end()) return;
  int wid = vit->second.window_id;
  auto wit = extension_virtual_windows.find(wid);
  if (wit != extension_virtual_windows.end()) {
    auto& ids = wit->second.tab_ids;
    ids.erase(std::remove(ids.begin(), ids.end(), tab_id), ids.end());
  }
  extension_virtual_tabs.erase(vit);
}

static void extension_view_closed(uint32_t view_id) {
  action_ui_destroy_view(view_id);
  extension_hidden_tab_forget(view_id);
  for (auto it = extension_runtimes.begin(); it != extension_runtimes.end();) {
    ExtensionRuntime* rt = it->second.get();
    rt->views.erase(view_id);
    rt->enabled_views.erase(view_id);
    if (rt->views.empty()) {
      extension_stop_background(rt);
      it = extension_runtimes.erase(it);
    } else {
      if (rt->enabled_views.empty()) extension_stop_background(rt);
      ++it;
    }
  }
}

static void extension_remove_runtime(ExtensionRuntime* rt, bool delete_storage) {
  if (!rt) return;
  action_ui_close_popups_for_runtime(rt->key);
  extension_close_all_os_notifications(rt);
  extension_stop_background(rt);
  if (delete_storage && !rt->storage_file.empty()) unlink(rt->storage_file.c_str());
  if (delete_storage && !rt->permissions_file.empty()) unlink(rt->permissions_file.c_str());
  if (delete_storage && !rt->dnr_file.empty()) unlink(rt->dnr_file.c_str());
  if (!rt->background_html_path.empty()) unlink(rt->background_html_path.c_str());
}

static void extension_update_view(View* v, const std::string& ext_id, const std::string& path, bool enabled) {
  ExtensionRuntime* rt = extension_get_runtime(v, ext_id, path);
  if (!rt) return;
  if (enabled) {
    rt->enabled_views.insert(v->id);
    if (!rt->background_client) extension_start_background(rt);
  } else {
    rt->enabled_views.erase(v->id);
    if (rt->enabled_views.empty()) extension_stop_background(rt);
  }
  action_ui_rebuild_view(v->id);
}

static void extension_enable_view(View* v, const std::string& ext_id, bool enabled) {
  std::string key = extension_runtime_key(v, ext_id);
  auto it = extension_runtimes.find(key);
  if (it == extension_runtimes.end()) return;
  ExtensionRuntime* rt = it->second.get();
  if (enabled) {
    rt->enabled_views.insert(v->id);
    if (!rt->background_client) extension_start_background(rt);
  } else {
    rt->enabled_views.erase(v->id);
    if (rt->enabled_views.empty()) extension_stop_background(rt);
    action_ui_close_popups_for_runtime(key);
  }
  action_ui_rebuild_view(v->id);
}

static void extension_remove_view_extension(View* v, const std::string& ext_id) {
  std::string key = extension_runtime_key(v, ext_id);
  auto it = extension_runtimes.find(key);
  if (it == extension_runtimes.end()) return;
  ExtensionRuntime* rt = it->second.get();
  rt->views.erase(v->id);
  rt->enabled_views.erase(v->id);
  action_ui_close_popups_for_runtime(key);
  if (rt->enabled_views.empty()) extension_stop_background(rt);
  action_ui_rebuild_view(v->id);
  if (rt->views.empty()) {
    extension_remove_runtime(rt, true);
    extension_runtimes.erase(it);
  }
}

static void apply_extension_scripts(View* v, const std::string& ext_id) {
  auto it = v->extensions.find(ext_id);
  if (it == v->extensions.end() || !it->second.enabled) return;
  std::string folder = it->second.path;
  std::string manifest_text = read_text_file(folder + "/manifest.json");
  if (manifest_text.empty()) return;
  CefRefPtr<CefValue> parsed = CefParseJSON(manifest_text, JSON_PARSER_RFC);
  if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) return;
  CefRefPtr<CefDictionaryValue> manifest = parsed->GetDictionary();
  CefRefPtr<CefListValue> scripts = manifest->GetList("content_scripts");
  if (!scripts) return;
  std::string base_url = "chrome-extension://" + ext_id + "/";
  std::string manifest_literal = json_quote(manifest_text);
  std::string isolated_setup =
    "(function(){\n"
    "if (!window.__wv2_ext_install) {\n" + extension_runtime_js() + "\n"
    "  if (window.__wv2_ext_set_isolated) window.__wv2_ext_set_isolated();\n"
    "  window.__wv2_ext_install(function(payload) {\n"
    "    var s; try { s = JSON.stringify(payload); } catch (e) { return; }\n"
    "    if (window.__wv2_binding) { try { window.__wv2_binding(s); } catch (e) {} }\n"
    "  });\n"
    "}\n"
 + extension_fetch_rewrite_js() +
    "})();\n";
  for (size_t i = 0; i < scripts->GetSize(); i++) {
    CefRefPtr<CefDictionaryValue> cs = scripts->GetDictionary(i);
    if (!cs) continue;
    CefRefPtr<CefListValue> matches = cs->GetList("matches");
    if (!matches || matches->GetSize() == 0) continue;
    std::vector<std::string> patterns;
    for (size_t m = 0; m < matches->GetSize(); m++)
      patterns.push_back(matches->GetString(m).ToString());
    std::string match = extension_match_check(patterns);
    std::string guard = "try {\n" + match + "\n";
    std::string run_at = cs->GetString("run_at").ToString();
    CefRefPtr<CefListValue> js_list = cs->GetList("js");
    if (js_list) {
      for (size_t j = 0; j < js_list->GetSize(); j++) {
        std::string file = js_list->GetString(j).ToString();
        std::string source;
        if (!extension_relative_file(folder, file, &source)) continue;
        std::string init =
          "var __wv2_ext_chrome = window.__wv2_ext_init(" + json_quote(ext_id) + "," +
          json_quote(base_url) + "," + manifest_literal + "," +
          json_quote(extension_permissions_state_json(extension_runtimes.count(extension_runtime_key(v, ext_id)) ? extension_runtimes[extension_runtime_key(v, ext_id)].get() : nullptr)) + ");\n"
          "if (!window.chrome) window.chrome = {};\n"
          "window.chrome.runtime = __wv2_ext_chrome.runtime;\n"
          "window.chrome.storage = __wv2_ext_chrome.storage;\n"
          "window.chrome.tabs = __wv2_ext_chrome.tabs;\n"
          "window.chrome.windows = __wv2_ext_chrome.windows;\n"
          "window.chrome.scripting = __wv2_ext_chrome.scripting;\n"
          "window.chrome.declarativeNetRequest = __wv2_ext_chrome.declarativeNetRequest;\n"
          "window.chrome.webRequest = __wv2_ext_chrome.webRequest;\n"
          "window.chrome.alarms = __wv2_ext_chrome.alarms;\n"
          "window.chrome.notifications = __wv2_ext_chrome.notifications;\n"
          "window.chrome.contextMenus = __wv2_ext_chrome.contextMenus;\n"
          "window.chrome.permissions = __wv2_ext_chrome.permissions;\n"
          "if (__wv2_ext_chrome.action) window.chrome.action = __wv2_ext_chrome.action;\n"
          "var __wv2_ext_webview = window.chrome.webview;\n"
          "var __wv2_ext_local_chrome = {runtime: __wv2_ext_chrome.runtime, storage: __wv2_ext_chrome.storage, "
          "tabs: __wv2_ext_chrome.tabs, windows: __wv2_ext_chrome.windows, "
          "scripting: __wv2_ext_chrome.scripting, declarativeNetRequest: __wv2_ext_chrome.declarativeNetRequest, "
          "webRequest: __wv2_ext_chrome.webRequest, alarms: __wv2_ext_chrome.alarms, "
          "notifications: __wv2_ext_chrome.notifications, contextMenus: __wv2_ext_chrome.contextMenus, "
          "permissions: __wv2_ext_chrome.permissions, action: __wv2_ext_chrome.action, "
          "i18n: __wv2_ext_chrome.i18n, webview: __wv2_ext_webview};\n";
        std::string body = init + "try {\n"
          "(function(chrome){\n" + source + "\n}).call(window, __wv2_ext_local_chrome);\n"
          "} catch (e) { try { console.error('WV2 extension error:', e); } catch (_) {} }\n";
        std::string wrapper = isolated_setup;
        if (run_at == "document_start") {
          wrapper += "(function(){\n" + match + "\n" + body + "})();";
        } else {
          wrapper += "(function(){\n" + match + "\n"
            "function __wv2_ext_run(){\n" + body + "}\n"
            "if (document.readyState === 'loading') "
            "document.addEventListener('DOMContentLoaded', __wv2_ext_run, {once:true}); "
            "else __wv2_ext_run();\n})();";
        }
        register_extension_script(v, ext_id, wrapper);
      }
    }
    CefRefPtr<CefListValue> css_list = cs->GetList("css");
    if (css_list) {
      for (size_t c = 0; c < css_list->GetSize(); c++) {
        std::string file = css_list->GetString(c).ToString();
        std::string css;
        if (!extension_relative_file(folder, file, &css)) continue;
        std::string wrapper =
          "(function(){\n" + guard +
          "var __wv2_ext_css = " + json_quote(css) + ";\n"
          "function __wv2_ext_inject(){var s=document.createElement('style');"
          "s.setAttribute('data-wv2-extension', " + json_quote(ext_id) + ");s.textContent=__wv2_ext_css;"
          "(document.head||document.documentElement||document).appendChild(s);}\n"
          "if (document.documentElement) __wv2_ext_inject();"
          "else document.addEventListener('readystatechange', __wv2_ext_inject, {once:true});\n"
          "} catch (e) {}\n})();";
        register_extension_script(v, ext_id, wrapper);
      }
    }
  }
}

static void remove_extension_scripts(View* v, const std::string& ext_id) {
  auto it = v->extensions.find(ext_id);
  if (it == v->extensions.end()) return;
  for (const auto& identifier : it->second.script_ids) {
    document_script_remove(v, identifier);
  }
  it->second.script_ids.clear();
}

static void send_created(View* view) {
  if (view->created_sent || view->pending_setup) return;
  view->created_sent = true;
  send_msg(make_msg(WV2_CREATED, view->id, 0));
}

// IsScriptEnabled: scripts of the page are turned off or on for the navigation starting now;
// ExecuteScript and the document-created scripts still run (they come through DevTools)
static void apply_script_enabled(View* view) {
  if (view->script_applied == view->script_enabled) return;
  view->script_applied = view->script_enabled;
  CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
  p->SetBool("value", !view->script_enabled);
  // The navigation goes on once this has arrived: the new page's scripts could be faster
  view->script_sending++;
  uint32_t id = view->id;
  auto sent = std::make_shared<bool>(false);
  auto arrived = [id, sent] {
    auto it = views.find(id);
    if (*sent || it == views.end()) return;
    *sent = true;
    if (--it->second->script_sending) return;
    std::vector<std::function<void()>> waiting;
    waiting.swap(it->second->script_waiting);
    for (const auto& go : waiting) go();
  };
  // a page that hangs does not answer, and must not keep the application from leaving it
  CefPostDelayedTask(TID_UI, base::BindOnce([](std::function<void()> f) { f(); }, std::function<void()>(arrived)), 2000);
  devtools_then(view, "Emulation.setScriptExecutionDisabled", p,
                [arrived](bool, CefRefPtr<CefDictionaryValue>) { arrived(); });
  frame_sessions_send(view, "Emulation.setScriptExecutionDisabled", p);
}

static void register_bootstrap(View* view) {
  if (!view->bootstrap_id.empty()) {
    CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
    p->SetString("identifier", view->bootstrap_id);
    devtools_call(view, "Page.removeScriptToEvaluateOnNewDocument", p, nullptr);
    view->bootstrap_id.clear();
  }
  CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
  p->SetString("source", bootstrap_script(view));
  int id;
  devtools_call(view, "Page.addScriptToEvaluateOnNewDocument", p, &id);
  view->document_script_requests[id] = 0;  // 0: our bootstrap
  view->pending_setup++;
}

// ---------------------------------------------------------------------------
// Web resources served by Wine (WebResourceRequested)

static int web_resource_context_for_type(CefRequest::ResourceType type) {
  switch (type) {
    case RT_MAIN_FRAME:
    case RT_SUB_FRAME: return 1;          // DOCUMENT
    case RT_STYLESHEET: return 2;         // STYLESHEET
    case RT_IMAGE: return 3;              // IMAGE
    case RT_MEDIA: return 4;              // MEDIA
    case RT_FONT_RESOURCE: return 5;      // FONT
    case RT_SCRIPT: return 6;             // SCRIPT
    case RT_XHR: return 7;                // XML_HTTP_REQUEST
    case RT_PING: return 14;              // PING
    case RT_CSP_REPORT: return 15;        // CSP_VIOLATION_REPORT
    case RT_FAVICON: return 3;            // IMAGE
    default: return 16;                   // OTHER
  }
}

// The application's answer to WebResourceRequested
struct ResourceAnswer {
  std::mutex lock;
  bool handled = false;
  int status = 0;
  std::string reason, headers, body;
};

// Serves the response the application set in WebResourceRequested
class WineResourceHandler : public CefResourceHandler {
 public:
  explicit WineResourceHandler(std::shared_ptr<ResourceAnswer> answer) : answer_(std::move(answer)) {}

  bool Open(CefRefPtr<CefRequest>, bool& handle_request, CefRefPtr<CefCallback>) override {
    handle_request = true;
    return true;
  }

  void GetResponseHeaders(CefRefPtr<CefResponse> response, int64_t& length, CefString&) override {
    std::lock_guard<std::mutex> lock(answer_->lock);
    const std::string& headers = answer_->headers;
    response->SetStatus(answer_->status ? answer_->status : 200);
    response->SetStatusText(answer_->reason);
    CefResponse::HeaderMap map;
    size_t pos = 0;
    while (pos < headers.size()) {
      size_t end = headers.find("\r\n", pos);
      if (end == std::string::npos) end = headers.size();
      std::string line = headers.substr(pos, end - pos);
      size_t colon = line.find(':');
      if (colon != std::string::npos) {
        std::string name = line.substr(0, colon), value = line.substr(colon + 1);
        while (!value.empty() && value[0] == ' ') value.erase(0, 1);
        map.insert({name, value});
        if (!strcasecmp(name.c_str(), "Content-Type")) {
          size_t semi = value.find(';');
          response->SetMimeType(value.substr(0, semi));
        }
      }
      pos = end + 2;
    }
    response->SetHeaderMap(map);
    length = static_cast<int64_t>(answer_->body.size());
  }

  bool Read(void* out, int size, int& read, CefRefPtr<CefResourceReadCallback>) override {
    std::lock_guard<std::mutex> lock(answer_->lock);
    const std::string& body = answer_->body;
    read = static_cast<int>(std::min<size_t>(size, body.size() - offset_));
    if (read <= 0) {
      read = 0;
      return false;
    }
    memcpy(out, body.data() + offset_, read);
    offset_ += read;
    return true;
  }

  void Cancel() override {}

 private:
  std::shared_ptr<ResourceAnswer> answer_;
  size_t offset_ = 0;
  IMPLEMENT_REFCOUNTING(WineResourceHandler);
};

static std::string header_map_text(const CefRequest::HeaderMap& map) {
  std::string out;
  for (const auto& kv : map) out += kv.first.ToString() + ": " + kv.second.ToString() + "\r\n";
  return out;
}

static const size_t request_body_most = 32u << 20;
// The body of a request: false without one, if a part of it is not known here (a blob, a stream),
// or if it is too large to pass on
static bool request_body(CefRefPtr<CefRequest> request, std::string* out) {
  CefRefPtr<CefPostData> post = request->GetPostData();
  if (!post || post->HasExcludedElements()) return false;
  CefPostData::ElementVector elements;
  post->GetElements(elements);
  for (const auto& e : elements) {
    if (e->GetType() == PDE_TYPE_BYTES) {
      size_t at = out->size(), n = e->GetBytesCount();
      if (at + n > request_body_most) return false;
      out->resize(at + n);
      if (n) e->GetBytes(n, &(*out)[at]);
    } else if (e->GetType() == PDE_TYPE_FILE) {
      std::ifstream file(e->GetFile().ToString(), std::ios::binary | std::ios::ate);
      if (!file || file.tellg() < 0 || out->size() + static_cast<size_t>(file.tellg()) > request_body_most) return false;
      file.seekg(0);
      out->append(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    } else {
      return false;   // a blob
    }
  }
  return true;
}

// WebResourceResponseReceived: the application is told when the headers are there, and may ask
// for the content later. It is kept while the application holds the response.
struct ResponseContent {
  std::mutex lock;
  uint32_t view = 0;
  std::string data;
  bool complete = false, failed = false, none = false, dropped = false;
  std::vector<uint32_t> waiting;    // GetContent requests
  ~ResponseContent() { clear(); }
  void clear();
};
static std::mutex response_contents_lock;
static std::map<uint64_t, std::shared_ptr<ResponseContent>> response_contents;
static uint64_t response_contents_next;
static const size_t response_content_most = 123u << 20;    // WebView2 gives none of a larger one
// Of all responses that applications hold, the contents of the latest are kept
static const size_t response_contents_most = 256u << 20;
static std::atomic<size_t> response_contents_size{0};

// (with response_contents_lock held)
static void response_contents_trim() {
  for (auto it = response_contents.begin(); it != response_contents.end() && response_contents_size > response_contents_most; ++it) {
    ResponseContent& c = *it->second;
    std::lock_guard<std::mutex> lock(c.lock);
    if (!c.complete || !c.waiting.empty() || c.data.empty()) continue;
    hlog("response_content_forget view=%u content=%llu size=%zu", c.view, (unsigned long long)it->first, c.data.size());
    c.clear();
    c.failed = true;
  }
}

void ResponseContent::clear() {
  response_contents_size -= data.size();
  std::string().swap(data);
}

static void response_content_reply(ResponseContent& c, uint32_t req) {
  if (c.failed) send_msg(make_msg(WV2_RESPONSE_CONTENT_RESULT, c.view, req, {"0"}));
  else if (c.none) send_msg(make_msg(WV2_RESPONSE_CONTENT_RESULT, c.view, req, {"2"}));
  else send_msg(make_msg(WV2_RESPONSE_CONTENT_RESULT, c.view, req, {"1", c.data}));
}
static void response_content_asked(uint32_t view, uint32_t req, uint64_t id) {
  std::shared_ptr<ResponseContent> c;
  {
    std::lock_guard<std::mutex> lock(response_contents_lock);
    auto it = response_contents.find(id);
    if (it != response_contents.end() && it->second->view == view) c = it->second;
  }
  if (!c) {
    send_msg(make_msg(WV2_RESPONSE_CONTENT_RESULT, view, req, {"0"}));
    return;
  }
  std::lock_guard<std::mutex> lock(c->lock);
  if (c->complete || c->none) response_content_reply(*c, req);
  else c->waiting.push_back(req);
}
static void response_content_complete(const std::shared_ptr<ResponseContent>& c, bool ok) {
  std::lock_guard<std::mutex> lock(c->lock);
  if (c->complete) return;
  c->complete = true;
  c->failed = !ok && !c->none;
  for (uint32_t req : c->waiting) response_content_reply(*c, req);
  c->waiting.clear();
}
static void response_content_drop(uint64_t id) {
  std::lock_guard<std::mutex> lock(response_contents_lock);
  auto it = response_contents.find(id);
  if (it == response_contents.end()) return;
  {
    std::lock_guard<std::mutex> content(it->second->lock);
    if (it->second->waiting.empty()) {   // otherwise it goes once it was given
      it->second->dropped = true;
      it->second->clear();
    }
  }
  response_contents.erase(it);
}
static void response_contents_end(uint32_t view) {   // the WebView is gone
  std::lock_guard<std::mutex> lock(response_contents_lock);
  for (auto it = response_contents.begin(); it != response_contents.end();)
    if (it->second->view == view) it = response_contents.erase(it);
    else ++it;
}

// Passes the content on as it comes, and keeps a copy
class ContentKeeper : public CefResponseFilter {
 public:
  explicit ContentKeeper(std::shared_ptr<ResponseContent> content) : content_(std::move(content)) {}
  bool InitFilter() override { return true; }
  FilterStatus Filter(void* in, size_t in_size, size_t& read, void* out, size_t out_size, size_t& written) override {
    read = written = std::min(in ? in_size : 0, out_size);
    if (!read) return RESPONSE_FILTER_DONE;
    memcpy(out, in, read);
    std::lock_guard<std::mutex> lock(content_->lock);
    if (!content_->dropped && !content_->none) {
      if (content_->data.size() + read > response_content_most) {
        content_->none = true;
        content_->clear();
      } else {
        content_->data.append(static_cast<char*>(in), read);
        response_contents_size += read;
      }
    }
    return read < in_size ? RESPONSE_FILTER_NEED_MORE_DATA : RESPONSE_FILTER_DONE;
  }

 private:
  std::shared_ptr<ResponseContent> content_;
  IMPLEMENT_REFCOUNTING(ContentKeeper);
};

// What the handlers of the application's requests and of its virtual hosts share
class ResponseReporter : public CefResourceRequestHandler {
 public:
  explicit ResponseReporter(uint32_t view) : view_(view) {}
  void OnResourceRedirect(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest> request,
                          CefRefPtr<CefResponse> response, CefString&) override {
    report(request, response, false);
  }
  bool OnResourceResponse(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest> request,
                          CefRefPtr<CefResponse> response) override {
    report(request, response, true);
    return false;
  }
  CefRefPtr<CefResponseFilter> GetResourceResponseFilter(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                                         CefRefPtr<CefRequest>, CefRefPtr<CefResponse>) override {
    return content_ && !content_->none ? new ContentKeeper(content_) : nullptr;
  }
  void OnResourceLoadComplete(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest>,
                              CefRefPtr<CefResponse>, URLRequestStatus status, int64_t) override {
    if (!content_) return;
    response_content_complete(content_, status == UR_SUCCESS);
    content_.reset();
    if (response_contents_size <= response_contents_most) return;
    std::lock_guard<std::mutex> lock(response_contents_lock);
    response_contents_trim();
  }

 protected:
  uint32_t view_;
  // on the IO thread, with state_lock held
  View* view() {
    auto it = views.find(view_);
    return it != views.end() ? it->second : nullptr;
  }

 private:
  void report(CefRefPtr<CefRequest> request, CefRefPtr<CefResponse> response, bool has_content) {
    CEF_REQUIRE_IO_THREAD();
    if (!request || !response) return;
    {
      std::lock_guard<std::recursive_mutex> state(state_lock);
      View* v = view();
      if (!v || !(v->event_flags & 128)) return;
    }
    CefRequest::HeaderMap sent;
    CefResponse::HeaderMap got;
    request->GetHeaderMap(sent);
    response->GetHeaderMap(got);
    std::string body;
    bool has_body = request_body(request, &body);
    auto content = std::make_shared<ResponseContent>();
    content->view = view_;
    content->complete = !has_content;
    content->failed = !has_content;   // a redirect has none
    // (a download goes to the application as one, not here)
    content->none = strncasecmp(response->GetHeaderByName("Content-Disposition").ToString().c_str(), "attachment", 10) == 0;
    uint64_t id;
    {
      std::lock_guard<std::recursive_mutex> state(state_lock);
      if (!view()) return;    // closed meanwhile: nobody would drop the content
      std::lock_guard<std::mutex> lock(response_contents_lock);
      id = ++response_contents_next;
      response_contents[id] = content;
    }
    if (content_) response_content_complete(content_, false);
    content_ = has_content ? content : nullptr;
    hlog("resource_response view=%u url=%s status=%d content=%llu", view_, request->GetURL().ToString().c_str(),
         response->GetStatus(), (unsigned long long)id);
    send_msg(make_msg(WV2_RESOURCE_RESPONSE, view_, 0,
        {request->GetURL().ToString(), request->GetMethod().ToString(), header_map_text(sent),
         std::to_string(response->GetStatus()), response->GetStatusText().ToString(), header_map_text(got),
         std::to_string(id), has_body ? "1" : "0", body}));
  }
  std::shared_ptr<ResponseContent> content_;
};

class ResourceRequestHandler : public ResponseReporter {
 public:
  ResourceRequestHandler(uint32_t view, bool intercept) : ResponseReporter(view), intercept_(intercept) {}
  // WebResourceRequested is raised before the request starts: a response the application
  // sets is served, and without one the request goes to the network as the application
  // left it (address, method, headers), as with WebView2
  ReturnValue OnBeforeResourceLoad(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest> request,
                                   CefRefPtr<CefCallback> callback) override {
    answer_.reset();
    if (!intercept_ || !request) return RV_CONTINUE;
    CefRequest::HeaderMap headers;
    request->GetHeaderMap(headers);
    std::string url = request->GetURL().ToString(), method = request->GetMethod().ToString();
    {
      // the request restarts at the address the application gave it: not asked again
      std::lock_guard<std::mutex> lock(rewritten_lock());
      auto it = rewritten().find(std::make_pair(view_, url));
      if (it != rewritten().end()) {
        rewritten().erase(it);
        return RV_CONTINUE;
      }
    }
    auto answer = std::make_shared<ResourceAnswer>();
    answer_ = answer;
    std::string body;
    bool has_body = request_body(request, &body);
    hlog("resource_ask view=%u url=%s", view_, url.c_str());
    request_async(make_msg(WV2_RESOURCE_REQUEST, view_, 0,
                           {url, method, header_map_text(headers),
                            std::to_string(web_resource_context_for_type(request->GetResourceType())),
                            has_body ? "1" : "0", body}),
                  [answer, request, callback, url, method, view = view_](const Msg& reply) {
                    {
                      std::lock_guard<std::mutex> lock(answer->lock);
                      answer->handled = reply.num(0) != 0;
                      if (answer->handled) {
                        answer->status = static_cast<int>(reply.num(1));
                        answer->reason = reply.str(2);
                        answer->headers = reply.str(3);
                        answer->body = reply.str(4);
                      }
                    }
                    hlog("resource_answer view=%u handled=%d fields=%zu", view, answer->handled ? 1 : 0,
                         reply.fields.size());
                    if (!answer->handled && reply.fields.size() > 3) apply_request_changes(view, request, url, method, reply);
                    callback->Continue();
                  });
    return RV_CONTINUE_ASYNC;
  }
  CefRefPtr<CefResourceHandler> GetResourceHandler(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                                   CefRefPtr<CefRequest>) override {
    if (!answer_) return nullptr;
    {
      std::lock_guard<std::mutex> lock(answer_->lock);
      if (!answer_->handled) return nullptr;
    }
    return new WineResourceHandler(answer_);
  }
 private:
  // the address, method, headers and body the application left on a request it did not answer
  static std::mutex& rewritten_lock() { static std::mutex m; return m; }
  static std::multiset<std::pair<uint32_t, std::string>>& rewritten() {
    static std::multiset<std::pair<uint32_t, std::string>> s;
    return s;
  }
  static void apply_request_changes(uint32_t view, CefRefPtr<CefRequest> request, const std::string& url,
                                    const std::string& method, const Msg& reply) {
    std::string new_url = reply.str(1), new_method = reply.str(2), text = reply.str(3);
    if (!new_url.empty() && new_url != url) {
      {
        std::lock_guard<std::mutex> lock(rewritten_lock());
        rewritten().insert(std::make_pair(view, new_url));
      }
      request->SetURL(new_url);
    }
    if (!new_method.empty() && new_method != method) request->SetMethod(new_method);
    CefRequest::HeaderMap map;
    size_t pos = 0;
    while (pos < text.size()) {
      size_t end = text.find("\r\n", pos);
      if (end == std::string::npos) end = text.size();
      std::string line = text.substr(pos, end - pos);
      size_t colon = line.find(':');
      if (colon != std::string::npos) {
        std::string value = line.substr(colon + 1);
        while (!value.empty() && value[0] == ' ') value.erase(0, 1);
        map.insert({line.substr(0, colon), value});
      }
      pos = end + 2;
    }
    CefRequest::HeaderMap old_map;
    request->GetHeaderMap(old_map);
    if (map != old_map) request->SetHeaderMap(map);
    if (reply.fields.size() > 5 && reply.num(4)) {
      CefRefPtr<CefPostData> post = CefPostData::Create();
      if (!reply.str(5).empty()) {
        CefRefPtr<CefPostDataElement> element = CefPostDataElement::Create();
        element->SetToBytes(reply.str(5).size(), reply.str(5).data());
        post->AddElement(element);
      }
      request->SetPostData(post);
    }
  }
  bool intercept_;
  std::shared_ptr<ResourceAnswer> answer_;
  IMPLEMENT_REFCOUNTING(ResourceRequestHandler);
};

class VirtualHostResourceRequestHandler : public ResponseReporter {
 public:
  VirtualHostResourceRequestHandler(uint32_t view, std::string root) : ResponseReporter(view), root_(std::move(root)) {}
  CefRefPtr<CefResourceHandler> GetResourceHandler(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                                   CefRefPtr<CefRequest> request) override {
    std::string url = request->GetURL().ToString();
    std::string path;
    size_t scheme = url.find("://");
    if (scheme != std::string::npos) {
      size_t slash = url.find('/', scheme + 3);
      if (slash != std::string::npos) path = url.substr(slash);
    }
    size_t mark = path.find_first_of("?#");
    if (mark != std::string::npos) path.resize(mark);
    path = url_decode_path(path);
    if (path.empty() || path.back() == '/') path += "index.html";
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos <= path.size()) {
      size_t next = path.find('/', pos);
      if (next == std::string::npos) next = path.size();
      std::string part = path.substr(pos, next - pos);
      if (!part.empty() && part != ".") {
        if (part == "..") { parts.clear(); break; }
        parts.push_back(part);
      }
      if (next == path.size()) break;
      pos = next + 1;
    }
    bool bad = parts.empty() || path.find("..") != std::string::npos;
    std::string full = bad ? root_ : resolve_path_case(root_, parts);
    CefRefPtr<CefStreamReader> stream = bad ? nullptr : CefStreamReader::CreateForFile(full);
    if (!stream) {
      static const std::string not_found = "Not Found";
      return new CefStreamResourceHandler(404, "Not Found", "text/plain", CefResponse::HeaderMap(),
                                          CefStreamReader::CreateForData((void*)not_found.data(), not_found.size()));
    }
    std::string ext;
    size_t dot = full.rfind('.');
    if (dot != std::string::npos) ext = full.substr(dot + 1);
    CefString mime = CefGetMimeType(ext);
    if (mime.empty()) mime = "application/octet-stream";
    return new CefStreamResourceHandler(mime, stream);
  }
 private:
  std::string root_;
  IMPLEMENT_REFCOUNTING(VirtualHostResourceRequestHandler);
};

// Requests no page makes (service worker scripts and their fetches, workers started by
// workers, shared workers) reach no browser's handler: a scheme handler factory, which the
// whole storage uses, serves virtual host mappings to them
class VirtualHostSchemeFactory : public CefSchemeHandlerFactory {
 public:
  CefRefPtr<CefResourceHandler> Create(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, const CefString&,
                                       CefRefPtr<CefRequest> request) override {
    if (!request) return nullptr;
    std::string url = request->GetURL().ToString(), host;
    size_t scheme = url.find("://");
    if (scheme == std::string::npos) return nullptr;
    size_t end = url.find_first_of("/:?#", scheme + 3);
    host = url.substr(scheme + 3, end == std::string::npos ? std::string::npos : end - (scheme + 3));
    for (char& c : host) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    std::string folder;
    {
      std::lock_guard<std::recursive_mutex> state(state_lock);
      std::lock_guard<std::mutex> vlock(virtual_hosts_lock);
      for (auto& kv : views) {
        auto hit = kv.second->virtual_hosts.find(host);
        if (hit != kv.second->virtual_hosts.end() && hit->second.second != 0) { folder = hit->second.first; break; }
      }
    }
    if (folder.empty()) return nullptr;
    CefRefPtr<VirtualHostResourceRequestHandler> handler = new VirtualHostResourceRequestHandler(0, folder);
    return handler->GetResourceHandler(browser, frame, request);
  }
  IMPLEMENT_REFCOUNTING(VirtualHostSchemeFactory);
};

// Reads from a string it owns
class OwnedDataReader : public CefReadHandler {
 public:
  explicit OwnedDataReader(std::string data) : data_(std::move(data)) {}
  size_t Read(void* ptr, size_t size, size_t n) override {
    size_t want = size * n, left = data_.size() - pos_;
    if (want > left) want = left - left % (size ? size : 1);
    memcpy(ptr, data_.data() + pos_, want);
    pos_ += want;
    return size ? want / size : 0;
  }
  int Seek(int64_t offset, int whence) override {
    int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (int64_t)pos_ : (int64_t)data_.size();
    int64_t to = base + offset;
    if (to < 0 || to > (int64_t)data_.size()) return -1;
    pos_ = (size_t)to;
    return 0;
  }
  int64_t Tell() override { return (int64_t)pos_; }
  int Eof() override { return pos_ >= data_.size(); }
  bool MayBlock() override { return false; }
 private:
  std::string data_;
  size_t pos_ = 0;
  IMPLEMENT_REFCOUNTING(OwnedDataReader);
};

static std::string html_text(const std::string& s) {
  std::string out;
  for (char c : s) {
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '"') out += "&quot;";
    else out += c;
  }
  return out;
}

// The listing of a folder at a file:///X:/ address, as a page at that address
static std::string drive_folder_listing(const std::string& url, const std::string& folder) {
  std::string base = url.substr(0, url.find_first_of("?#"));
  if (base.empty() || base.back() != '/') base += '/';
  std::string shown = std::string(1, static_cast<char>(toupper(static_cast<unsigned char>(base[8])))) + ":\\" +
                      url_decode_path(base.substr(sizeof("file:///C:/") - 1));
  for (char& c : shown) if (c == '/') c = '\\';
  std::vector<std::pair<bool, std::string>> entries;  // (is a file, name)
  if (DIR* d = opendir(folder.c_str())) {
    while (struct dirent* e = readdir(d)) {
      std::string name = e->d_name;
      if (name == "." || name == "..") continue;
      struct stat st;
      bool dir = stat((folder + "/" + name).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
      entries.push_back({!dir, name});
    }
    closedir(d);
  }
  std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
    if (a.first != b.first) return !a.first;
    return strcasecmp(a.second.c_str(), b.second.c_str()) < 0;
  });
  std::string html = "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><base href=\"" + html_text(base) +
                     "\"><title>Index of " + html_text(shown) + "</title></head><body><h1>Index of " +
                     html_text(shown) + "</h1><ul>";
  if (base.size() > sizeof("file:///C:/") - 1) html += "<li><a href=\"../\">[parent directory]</a></li>";
  for (const auto& e : entries) {
    std::string href = url_encode_path(e.second) + (e.first ? "" : "/");
    html += "<li><a href=\"" + html_text(href) + "\">" + html_text(e.second) + (e.first ? "" : "/") + "</a></li>";
  }
  return html + "</ul></body></html>";
}

// Pages at file:///C:/ addresses keep them, as on Windows: Chromium has no Windows drives,
// so this serves their files from the prefix's drives (drive_c, and dosdevices for the others)
class DriveFileSchemeFactory : public CefSchemeHandlerFactory {
 public:
  CefRefPtr<CefResourceHandler> Create(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, const CefString&,
                                       CefRefPtr<CefRequest> request) override {
    if (!request) return nullptr;
    std::string url = request->GetURL().ToString();
    std::string full = drive_file_path(url);
    struct stat st;
    if (full.empty() || stat(full.c_str(), &st) != 0) return nullptr;
    if (S_ISDIR(st.st_mode)) {
      std::string html = drive_folder_listing(url, full);
      return new CefStreamResourceHandler("text/html", CefStreamReader::CreateForHandler(
          new OwnedDataReader(std::move(html))));
    }
    CefRefPtr<CefStreamReader> stream = CefStreamReader::CreateForFile(full);
    if (!stream) return nullptr;
    std::string ext;
    size_t dot = full.rfind('.'), slash = full.rfind('/');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) ext = full.substr(dot + 1);
    CefString mime = CefGetMimeType(ext);
    if (mime.empty()) mime = "application/octet-stream";
    return new CefStreamResourceHandler(mime, stream);
  }
  IMPLEMENT_REFCOUNTING(DriveFileSchemeFactory);
};

static void register_drive_file_factory(CefRefPtr<CefRequestContext> ctx) {
  static CefRefPtr<DriveFileSchemeFactory> factory = new DriveFileSchemeFactory();
  if (ctx && !g_drive_c.empty()) ctx->RegisterSchemeHandlerFactory("file", "", factory);
}

static void register_virtual_host_factory(View* v, const std::string& host) {
  static CefRefPtr<VirtualHostSchemeFactory> factory = new VirtualHostSchemeFactory();
  CefRefPtr<CefRequestContext> ctx = v->request_context ? v->request_context : CefRequestContext::GetGlobalContext();
  if (!ctx) return;
  ctx->RegisterSchemeHandlerFactory("https", host, factory);
  ctx->RegisterSchemeHandlerFactory("http", host, factory);
}


static std::string dnr_lower(std::string value) {
  for (char& c : value) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  return value;
}

static bool dnr_list_has_ci(const std::vector<std::string>& list, const std::string& value) {
  std::string lower = dnr_lower(value);
  for (const auto& item : list) if (dnr_lower(item) == lower) return true;
  return false;
}

static std::string dnr_host_from_url(const std::string& url) {
  size_t scheme = url.find("://");
  if (scheme == std::string::npos) return "";
  size_t start = scheme + 3;
  size_t end = url.find_first_of("/?#", start);
  std::string host = url.substr(start, end == std::string::npos ? std::string::npos : end - start);
  size_t at = host.rfind('@');
  if (at != std::string::npos) host = host.substr(at + 1);
  size_t colon = host.find(':');
  if (colon != std::string::npos) host = host.substr(0, colon);
  return dnr_lower(host);
}

static bool dnr_domain_matches(const std::string& host, std::string domain) {
  if (host.empty() || domain.empty()) return false;
  domain = dnr_lower(domain);
  if (domain.rfind("*.", 0) == 0) domain = domain.substr(2);
  if (!domain.empty() && domain[0] == '.') domain = domain.substr(1);
  if (host == domain) return true;
  return host.size() > domain.size() && host.compare(host.size() - domain.size(), domain.size(), domain) == 0 &&
         host[host.size() - domain.size() - 1] == '.';
}

static std::string dnr_resource_type_name(cef_resource_type_t type) {
  switch (type) {
    case RT_MAIN_FRAME: return "main_frame";
    case RT_SUB_FRAME: return "sub_frame";
    case RT_STYLESHEET: return "stylesheet";
    case RT_SCRIPT: return "script";
    case RT_IMAGE: return "image";
    case RT_FONT_RESOURCE: return "font";
    case RT_MEDIA: return "media";
    case RT_XHR: return "xmlhttprequest";
    case RT_WORKER:
    case RT_SHARED_WORKER:
    case RT_SERVICE_WORKER: return "script";
    default: return "other";
  }
}

static std::string dnr_filter_to_regex(const std::string& filter) {
  std::string out;
  size_t i = 0;
  if (filter.compare(0, 2, "||") == 0) {
    out += "^[a-z][a-z0-9+.-]*://([^/]*\\.)?";
    i = 2;
  } else if (!filter.empty() && filter[0] == '|') {
    out += "^";
    i = 1;
  }
  for (; i < filter.size(); i++) {
    char c = filter[i];
    if (c == '|' && i + 1 == filter.size()) { out += "$"; continue; }
    if (c == '*') { out += ".*"; continue; }
    if (c == '^') { out += "(?:[^A-Za-z0-9_.\\-%]|$)"; continue; }
    if (strchr("\\^$.|?+()[]{}", c)) out += '\\';
    out += c;
  }
  return out;
}

static bool dnr_rule_matches(const DnrRule& rule, const std::string& url, const std::string& method,
                             const std::string& resource_type, const std::string& initiator) {
  if (!rule.resource_types.empty() && !dnr_list_has_ci(rule.resource_types, resource_type)) return false;
  if (!rule.excluded_resource_types.empty() && dnr_list_has_ci(rule.excluded_resource_types, resource_type)) return false;
  if (!rule.request_methods.empty() && !dnr_list_has_ci(rule.request_methods, method)) return false;
  if (!rule.excluded_request_methods.empty() && dnr_list_has_ci(rule.excluded_request_methods, method)) return false;
  std::string host = dnr_host_from_url(url);
  if (!rule.request_domains.empty()) {
    bool any = false;
    for (const auto& d : rule.request_domains) if (dnr_domain_matches(host, d)) { any = true; break; }
    if (!any) return false;
  }
  for (const auto& d : rule.excluded_request_domains) if (dnr_domain_matches(host, d)) return false;
  if (!rule.initiator_domains.empty() || !rule.excluded_initiator_domains.empty()) {
    std::string initiator_host = dnr_host_from_url(initiator);
    if (!rule.initiator_domains.empty()) {
      bool any = false;
      for (const auto& d : rule.initiator_domains) if (dnr_domain_matches(initiator_host, d)) { any = true; break; }
      if (!any) return false;
    }
    for (const auto& d : rule.excluded_initiator_domains) if (dnr_domain_matches(initiator_host, d)) return false;
  }
  if (rule.is_regex && !rule.regex_filter.empty()) {
    try {
      std::regex::flag_type flags = std::regex_constants::ECMAScript;
      if (!rule.case_sensitive) flags |= std::regex_constants::icase;
      std::regex re(rule.regex_filter, flags);
      if (!std::regex_search(url, re)) return false;
    } catch (...) { return false; }
  } else if (!rule.url_filter.empty()) {
    try {
      std::regex::flag_type flags = std::regex_constants::ECMAScript;
      if (!rule.case_sensitive) flags |= std::regex_constants::icase;
      std::regex re(dnr_filter_to_regex(rule.url_filter), flags);
      if (!std::regex_search(url, re)) return false;
    } catch (...) { return false; }
  } else if (rule.action != "allow") {
    // DNR rules require at least one filter; allow empty filter only for odd internal cases.
  }
  return true;
}

static std::string dnr_redirect_url(const DnrRule& rule, const std::string& url) {
  if (!rule.redirect_url.empty()) return rule.redirect_url;
  if (!rule.redirect_extension_path.empty() && !rule.extension_id.empty()) {
    std::string path = rule.redirect_extension_path;
    if (path.empty() || path[0] != '/') path = "/" + path;
    return "wv2-extension://" + rule.extension_id + path;
  }
  if (!rule.redirect_regex_substitution.empty() && !rule.regex_filter.empty()) {
    try {
      std::regex::flag_type flags = std::regex_constants::ECMAScript;
      if (!rule.case_sensitive) flags |= std::regex_constants::icase;
      std::regex re(rule.regex_filter, flags);
      std::string subst = rule.redirect_regex_substitution;
      // Chrome uses \1-style backreferences; ECMAScript regex_replace uses $1.
      for (size_t i = 0; i + 1 < subst.size(); i++) {
        if (subst[i] == '\\' && subst[i + 1] >= '0' && subst[i + 1] <= '9') {
          subst[i] = '$';
        }
      }
      return std::regex_replace(url, re, subst);
    } catch (...) { return ""; }
  }
  return "";
}

static std::vector<DnrRule> extension_collect_dnr_rules(View* v, const std::string& request_url) {
  std::vector<DnrRule> rules;
  if (!v) return rules;
  for (const auto& kv : v->extensions) {
    if (!kv.second.enabled) continue;
    auto it = extension_runtimes.find(extension_runtime_key(v, kv.first));
    if (it == extension_runtimes.end()) continue;
    ExtensionRuntime* rt = it->second.get();
    if (!extension_has_permission(rt, "declarativeNetRequest") &&
        !extension_has_permission(rt, "declarativeNetRequestWithHostAccess")) continue;
    if (!extension_host_permission_matches(rt, request_url)) continue;
    auto add = [&](const DnrRule& rule) {
      DnrRule copy = rule;
      copy.extension_id = rt->id;
      rules.push_back(std::move(copy));
    };
    for (const auto& set : rt->dnr_static)
      if (set.enabled) for (const auto& rule : set.rules) add(rule);
    for (const auto& rule : rt->dnr_dynamic) add(rule);
    for (const auto& rule : rt->dnr_session) add(rule);
  }
  std::sort(rules.begin(), rules.end(), [](const DnrRule& a, const DnrRule& b) {
    if (a.priority != b.priority) return a.priority > b.priority;
    return a.id < b.id;
  });
  return rules;
}

// A navigation waits for the application's NavigationStarting handler, which may show a dialog
// and take minutes. OnBeforeBrowse can only wait by stopping the browser for every WebView, so
// the navigation goes on from there and its network request waits here: the browser runs on,
// and the page stays until the answer.
// Only where there is sure to be a request: a page from a service worker, or one the browser
// kept for going back, comes without.
struct NavGate {
  uint64_t id = 0;
  int unanswered = 0;    // a redirect asks again
  bool cancel = false;
  bool refused = false;  // a request was
  bool shown = false;    // its page came without a request, before the answer
  std::string url;
  std::vector<std::function<void(bool)>> requests;  // what waits, called with whether to cancel
};
static std::mutex nav_gates_lock;
// by view and frame ("main" or its key): the frame's latest navigation
static std::map<std::pair<uint32_t, std::string>, std::shared_ptr<NavGate>> nav_gates;

// The sites with a service worker, by profile: its answer to a navigation is no request of the
// browser. DevTools tells of the stored ones when a WebView is made and of each new one before
// its script runs. A site stays when its worker is gone; it costs little.
static std::map<std::string, std::set<std::string>> worker_origins;  // UI thread

static std::string url_origin_key(const std::string& url) {
  CefURLParts parts;
  return CefParseURL(url, parts) ? CefString(&parts.origin).ToString() : "";
}

static void worker_origins_note(View* v, const std::string& params) {
  CefRefPtr<CefValue> parsed = CefParseJSON(params, JSON_PARSER_RFC);
  CefRefPtr<CefListValue> list = parsed && parsed->GetType() == VTYPE_DICTIONARY
                                     ? parsed->GetDictionary()->GetList("registrations") : nullptr;
  for (size_t i = 0; list && i < list->GetSize(); i++) {
    std::string origin = url_origin_key(list->GetDictionary(i)->GetString("scopeURL").ToString());
    if (worker_origins[extension_profile_key(v)].insert(origin).second)
      hlog("worker_origin view=%u %s", v->id, origin.c_str());
  }
}

static bool worker_possible(View* v, const std::string& url) {
  if (!v->workers_known) return true;
  std::string origin = url_origin_key(url);
  return origin.empty() || worker_origins[extension_profile_key(v)].count(origin);
}

// Whether a navigation to the address makes a request that can wait
static bool navigation_has_request(const std::string& url) {
  std::string scheme = url.substr(0, url.find(':'));
  for (char& c : scheme) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  return scheme == "http" || scheme == "https" || scheme == "file" || scheme == "data";
}

// Requests of a navigation that was replaced never go out: their callbacks would let them
static void nav_requests_end(std::vector<std::function<void(bool)>>&& requests, bool cancel) {
  for (auto& request : requests) request(cancel);
}

static std::shared_ptr<NavGate> nav_gate_close(uint32_t view, const std::string& frame, uint64_t id,
                                               const std::string& url) {
  std::vector<std::function<void(bool)>> replaced;
  std::shared_ptr<NavGate> gate;
  {
    std::lock_guard<std::mutex> lock(nav_gates_lock);
    std::shared_ptr<NavGate>& latest = nav_gates[std::make_pair(view, frame)];
    if (!latest || latest->id != id) {
      if (latest) replaced.swap(latest->requests);
      latest = std::make_shared<NavGate>();
      latest->id = id;
    }
    latest->unanswered++;
    latest->url = url;
    gate = latest;
  }
  nav_requests_end(std::move(replaced), true);
  return gate;
}

// A Cancel, as soon as it is there (IPC thread): the UI thread may be waiting for the answer
// about this navigation's redirect
static void nav_gate_refuse(const std::shared_ptr<NavGate>& gate) {
  std::vector<std::function<void(bool)>> requests;
  {
    std::lock_guard<std::mutex> lock(nav_gates_lock);
    gate->cancel = true;
    requests.swap(gate->requests);
    if (!requests.empty()) gate->refused = true;
  }
  nav_requests_end(std::move(requests), true);
}

// A page is shown in the frame. True: the application cancelled it. That is not to happen, a
// page without a request that waited: see navigation_can_wait.
static bool nav_gate_shown(uint32_t view, const std::string& frame, const std::string& url) {
  std::lock_guard<std::mutex> lock(nav_gates_lock);
  auto it = nav_gates.find(std::make_pair(view, frame));
  if (it == nav_gates.end()) return false;
  NavGate& gate = *it->second;
  if (gate.refused || gate.url != url || (!gate.cancel && !gate.unanswered)) return false;
  hlog("nav_shown_early view=%u frame=%s id=%llu cancelled=%d", view, frame.c_str(), (unsigned long long)gate.id,
       gate.cancel ? 1 : 0);
  gate.shown = true;
  return gate.cancel;
}

// One answer for the navigation: any Cancel is final, and it goes on once there are all
static void nav_gate_answer(const std::shared_ptr<NavGate>& gate, bool cancel) {
  std::vector<std::function<void(bool)>> requests;
  {
    std::lock_guard<std::mutex> lock(nav_gates_lock);
    gate->unanswered--;
    gate->cancel |= cancel;
    if (!gate->cancel && gate->unanswered) return;
    requests.swap(gate->requests);
    cancel = gate->cancel;
    if (cancel && !requests.empty()) gate->refused = true;
  }
  nav_requests_end(std::move(requests), cancel);
}

// Whether the frame's latest navigation was cancelled: its redirects are too
static bool nav_gate_cancelled(uint32_t view, const std::string& frame) {
  std::lock_guard<std::mutex> lock(nav_gates_lock);
  auto it = nav_gates.find(std::make_pair(view, frame));
  return it != nav_gates.end() && it->second->cancel;
}

// Whether the application cancelled this navigation
static bool nav_gate_cancelled_id(uint32_t view, const std::string& frame, uint64_t id) {
  std::lock_guard<std::mutex> lock(nav_gates_lock);
  auto it = nav_gates.find(std::make_pair(view, frame));
  return it != nav_gates.end() && it->second->id == id && it->second->cancel;
}

// Whether a cancelled navigation is still the frame's latest and no request of it was refused
static bool nav_gate_missed(uint32_t view, const std::string& frame, const std::shared_ptr<NavGate>& gate) {
  std::lock_guard<std::mutex> lock(nav_gates_lock);
  auto it = nav_gates.find(std::make_pair(view, frame));
  return it != nav_gates.end() && it->second == gate && !gate->refused;
}

static void nav_gates_remove(uint32_t view, const std::string* frame = nullptr) {
  std::vector<std::function<void(bool)>> requests;
  {
    std::lock_guard<std::mutex> lock(nav_gates_lock);
    for (auto it = nav_gates.begin(); it != nav_gates.end();) {
      if (it->first.first != view || (frame && it->first.second != *frame)) { ++it; continue; }
      for (auto& request : it->second->requests) requests.push_back(std::move(request));
      it->second->requests.clear();
      it = nav_gates.erase(it);
    }
  }
  nav_requests_end(std::move(requests), true);
}

// The request of a navigation: waits at its frame's gate, then does what the handler for its
// address does
class NavigationRequestHandler : public CefResourceRequestHandler {
 public:
  NavigationRequestHandler(uint32_t view, std::string frame, CefRefPtr<CefResourceRequestHandler> next)
      : view_(view), frame_(std::move(frame)), next_(next) {}
  ReturnValue OnBeforeResourceLoad(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                                   CefRefPtr<CefRequest> request, CefRefPtr<CefCallback> callback) override {
    bool cancel = false;
    {
      std::lock_guard<std::mutex> lock(nav_gates_lock);
      auto it = nav_gates.find(std::make_pair(view_, frame_));
      if (it != nav_gates.end()) {
        cancel = it->second->cancel;
        if (cancel) it->second->refused = true;
        else if (it->second->unanswered) {
          hlog("nav_wait view=%u frame=%s id=%llu", view_, frame_.c_str(), (unsigned long long)it->second->id);
          CefRefPtr<NavigationRequestHandler> self = this;
          it->second->requests.push_back([self, browser, frame, request, callback](bool cancelled) {
            if (cancelled) callback->Cancel();
            else CefPostTask(TID_IO, base::BindOnce(&NavigationRequestHandler::Go, self, browser, frame, request, callback));
          });
          return RV_CONTINUE_ASYNC;
        }
      }
    }
    if (cancel) return RV_CANCEL;
    return next_ ? next_->OnBeforeResourceLoad(browser, frame, request, callback) : RV_CONTINUE;
  }
  CefRefPtr<CefCookieAccessFilter> GetCookieAccessFilter(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                                                         CefRefPtr<CefRequest> request) override {
    return next_ ? next_->GetCookieAccessFilter(browser, frame, request) : nullptr;
  }
  CefRefPtr<CefResourceHandler> GetResourceHandler(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                                                   CefRefPtr<CefRequest> request) override {
    return next_ ? next_->GetResourceHandler(browser, frame, request) : nullptr;
  }
  void OnResourceRedirect(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, CefRefPtr<CefRequest> request,
                          CefRefPtr<CefResponse> response, CefString& new_url) override {
    if (next_) next_->OnResourceRedirect(browser, frame, request, response, new_url);
  }
  bool OnResourceResponse(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, CefRefPtr<CefRequest> request,
                          CefRefPtr<CefResponse> response) override {
    return next_ && next_->OnResourceResponse(browser, frame, request, response);
  }
  CefRefPtr<CefResponseFilter> GetResourceResponseFilter(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                                                         CefRefPtr<CefRequest> request,
                                                         CefRefPtr<CefResponse> response) override {
    return next_ ? next_->GetResourceResponseFilter(browser, frame, request, response) : nullptr;
  }
  void OnResourceLoadComplete(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, CefRefPtr<CefRequest> request,
                              CefRefPtr<CefResponse> response, URLRequestStatus status, int64_t length) override {
    if (next_) next_->OnResourceLoadComplete(browser, frame, request, response, status, length);
  }
  void OnProtocolExecution(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, CefRefPtr<CefRequest> request,
                           bool& allow) override {
    if (next_) next_->OnProtocolExecution(browser, frame, request, allow);
  }

 private:
  void Go(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, CefRefPtr<CefRequest> request,
          CefRefPtr<CefCallback> callback) {
    switch (next_ ? next_->OnBeforeResourceLoad(browser, frame, request, callback) : RV_CONTINUE) {
      case RV_CANCEL: callback->Cancel(); break;
      case RV_CONTINUE: callback->Continue(); break;
      default: break;  // it continues the request itself
    }
  }
  uint32_t view_;
  std::string frame_;
  CefRefPtr<CefResourceRequestHandler> next_;
  IMPLEMENT_REFCOUNTING(NavigationRequestHandler);
};

static CefRefPtr<CefResourceRequestHandler> create_view_resource_request_handler(uint32_t view_id,
                                                                                const std::string& url,
                                                                                int context) {
  std::lock_guard<std::recursive_mutex> state(state_lock);
  {
    std::string host;
    size_t scheme = url.find("://");
    if (scheme != std::string::npos) {
      size_t slash = url.find('/', scheme + 3);
      host = url.substr(scheme + 3, slash == std::string::npos ? std::string::npos : slash - (scheme + 3));
    }
    for (char& c : host) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    std::lock_guard<std::mutex> vlock(virtual_hosts_lock);
    auto vit = views.find(view_id);
    if (vit != views.end()) {
      auto hit = vit->second->virtual_hosts.find(host);
      if (hit != vit->second->virtual_hosts.end() && hit->second.second != 0)
        return new VirtualHostResourceRequestHandler(view_id, hit->second.first);
    }
  }
  bool intercept = false, response_events = false;
  {
    std::lock_guard<std::mutex> lock(filters_lock);
    auto it = views.find(view_id);
    if (it == views.end()) return nullptr;
    std::string bare = url.substr(0, url.find('#'));
    for (const auto& f : it->second->filters)
      // (requests of shared and service workers do not come here)
      if ((f.kinds & 1) && resource_context_match(f.context, context) && resource_filter_match(f.pattern.c_str(), bare.c_str())) {
        intercept = true;
        break;
      }
    response_events = (it->second->event_flags & 128) != 0;
  }
  if (intercept || response_events) return new ResourceRequestHandler(view_id, intercept);
  return nullptr;
}

static std::atomic<uint64_t> next_webrequest_id{1};

static uint32_t extension_frame_id_for(View* v, CefRefPtr<CefFrame> frame) {
  if (!v || !frame || frame->IsMain()) return 0;
  std::string id = frame->GetIdentifier().ToString();
  auto it = v->frame_ids.find(id);
  if (it != v->frame_ids.end()) return it->second;
  for (const auto& kv : v->frame_identifiers) if (kv.second == id) return kv.first;
  return 0;
}

static std::string webrequest_headers_json(const CefRequest::HeaderMap& headers) {
  std::string out = "[";
  bool first = true;
  for (const auto& h : headers) {
    if (!first) out += ",";
    first = false;
    out += "{\"name\":" + json_quote(h.first.ToString()) + ",\"value\":" + json_quote(h.second.ToString()) + "}";
  }
  out += "]";
  return out;
}

static std::string webrequest_base_details(uint32_t view_id, uint32_t frame_id, const std::string& request_id,
                                           const std::string& url, const std::string& method,
                                           const std::string& type, const std::string& initiator) {
  uint64_t ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
  return std::string("{\"requestId\":") + json_quote(request_id) +
         ",\"url\":" + json_quote(url) + ",\"method\":" + json_quote(method) +
         ",\"frameId\":" + std::to_string(frame_id) + ",\"parentFrameId\":-1" +
         ",\"tabId\":" + std::to_string(view_id) +
         ",\"type\":" + json_quote(type) + ",\"initiator\":" + json_quote(initiator) +
         ",\"timeStamp\":" + std::to_string(ms) + "}";
}

static void extension_webrequest_event_ui(uint32_t view_id, std::string event_name, std::string details_json) {
  auto vit = views.find(view_id);
  if (vit == views.end() || !vit->second) return;
  View* v = vit->second;
  std::string request_url;
  {
    CefRefPtr<CefValue> dv = CefParseJSON(details_json, JSON_PARSER_RFC);
    if (dv && dv->GetType() == VTYPE_DICTIONARY) {
      CefRefPtr<CefDictionaryValue> dd = dv->GetDictionary();
      if (dd) request_url = dd->GetString("url").ToString();
    }
  }
  for (const auto& kv : v->extensions) {
    if (!kv.second.enabled) continue;
    auto it = extension_runtimes.find(extension_runtime_key(v, kv.first));
    if (it == extension_runtimes.end()) continue;
    ExtensionRuntime* rt = it->second.get();
    if (!extension_has_permission(rt, "webRequest") && !extension_has_permission(rt, "webRequestBlocking")) continue;
    if (!request_url.empty() && !extension_host_permission_matches(rt, request_url)) continue;
    std::string js = "window.__wv2_ext_wr_event && window.__wv2_ext_wr_event(" +
                     json_quote(rt->id) + "," + json_quote(event_name) + "," +
                     json_quote(details_json) + ");";
    if (rt->background_browser && rt->background_ready) extension_eval_background(rt->key, js);
    for (uint32_t vid : rt->enabled_views) {
      auto vvit = views.find(vid);
      if (vvit == views.end() || !vvit->second || !vvit->second->browser) continue;
      View* vv = vvit->second;
      CefRefPtr<CefFrame> main = vv->browser->GetMainFrame();
      std::string url = main ? main->GetURL().ToString() : "";
      if (url.rfind("wv2-extension://", 0) != 0 && url.rfind("chrome-extension://", 0) != 0) continue;
      for (const auto& fr : extension_view_frames(vv)) extension_run_in_frame(vv, fr.first, rt->id, js);
    }
  }
}

static void extension_webrequest_dispatch(uint32_t view_id, std::string event_name, std::string details_json) {
  CefPostTask(TID_UI, base::BindOnce(&extension_webrequest_event_ui, view_id,
                                     std::move(event_name), std::move(details_json)));
}

struct WebRequestHeaderMod {
  std::string name, value;
  bool remove = false;
};

struct PendingWebRequestBlock {
  uint32_t view_id = 0;
  CefRefPtr<CefCallback> callback;
  CefRefPtr<CefRequest> request;
  std::string block_id, event_name, details_json, url, request_id, method, type, initiator;
  uint32_t frame_id = 0;
  int remaining = 0, stage = 0;
  bool cancel = false, headers_replace = false, completed = false;
  std::string redirect_url;
  std::vector<WebRequestHeaderMod> header_mods;
  // the handler after the extensions' (WebResourceRequested), run once they are done
  CefRefPtr<CefResourceRequestHandler> next;
  CefRefPtr<CefBrowser> browser;
  CefRefPtr<CefFrame> frame;
};

static std::mutex webrequest_block_lock;
static std::map<std::string, std::shared_ptr<PendingWebRequestBlock>> webrequest_blocks;
static std::atomic<uint64_t> next_webrequest_block_id{1};

static void extension_webrequest_block_io(std::shared_ptr<PendingWebRequestBlock> pending);

struct WebRequestResponseState {
  std::mutex mutex;
  CefRefPtr<CefCallback> open_callback;
  bool cancel = false;
  bool redirect_set = false;
  std::string redirect_url;
  bool headers_set = false;
  CefResponse::HeaderMap headers;
  bool finished = false;
  bool cancelled = false;
};

struct PendingWebRequestResponse {
  int remaining = 0;
  bool completed = false;
  bool cancel = false;
  bool redirect_set = false;
  std::string redirect_url;
  bool headers_set = false;
  CefResponse::HeaderMap headers;
  std::shared_ptr<WebRequestResponseState> state;
};

static std::mutex webrequest_response_lock;
static std::map<std::string, std::shared_ptr<PendingWebRequestResponse>> webrequest_response_blocks;

static void webrequest_response_continue_io(std::shared_ptr<WebRequestResponseState> state) {
  if (!state) return;
  CefRefPtr<CefCallback> cb;
  bool cancel = false, cancelled = false;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->finished = true;
    cb = state->open_callback;
    cancel = state->cancel;
    cancelled = state->cancelled;
  }
  if (!cb || cancelled) return;
  if (cancel) cb->Cancel();
  else cb->Continue();
}

static void extension_webrequest_response_dispatch_ui(std::shared_ptr<WebRequestResponseState> state,
                                                      uint32_t view_id, std::string details_json,
                                                      std::string url) {
  if (!state) return;
  struct Target { std::string key, id; };
  std::vector<Target> targets;
  auto vit = views.find(view_id);
  if (vit != views.end() && vit->second) {
    View* v = vit->second;
    for (const auto& kv : v->extensions) {
      if (!kv.second.enabled) continue;
      auto it = extension_runtimes.find(extension_runtime_key(v, kv.first));
      if (it == extension_runtimes.end()) continue;
      ExtensionRuntime* rt = it->second.get();
      if (!extension_has_permission(rt, "webRequestBlocking")) continue;
      if (!extension_has_permission(rt, "webRequest") && !extension_has_permission(rt, "webRequestBlocking")) continue;
      if (!extension_host_permission_matches(rt, url)) continue;
      if (rt->background_browser && rt->background_ready) targets.push_back({rt->key, rt->id});
    }
  }
  if (targets.empty()) {
    CefPostTask(TID_IO, base::BindOnce(&webrequest_response_continue_io, state));
    return;
  }
  std::string block_id = std::to_string(next_webrequest_block_id.fetch_add(1));
  auto pending = std::make_shared<PendingWebRequestResponse>();
  pending->state = state;
  pending->remaining = static_cast<int>(targets.size());
  {
    std::lock_guard<std::mutex> lock(webrequest_response_lock);
    webrequest_response_blocks[block_id] = pending;
  }
  for (const auto& t : targets) {
    std::string js = "window.__wv2_ext_wr_block_event && window.__wv2_ext_wr_block_event(" +
                     json_quote(t.id) + "," + json_quote("onHeadersReceived") + "," +
                     json_quote(details_json) + "," + json_quote(block_id) + ");";
    extension_eval_background(t.key, js);
  }
}

struct PendingWebRequestAuth {
  uint32_t view_id = 0;
  CefRefPtr<CefAuthCallback> callback;
  std::string block_id, url, details_json, host, realm, scheme, user, pass;
  int port = 0, remaining = -1;
  bool is_proxy = false, completed = false, cancel = false, auth_set = false;
};
static std::mutex webrequest_auth_lock;
static std::map<std::string, std::shared_ptr<PendingWebRequestAuth>> webrequest_auth_blocks;
static std::atomic<uint64_t> next_webrequest_auth_id{1};

static bool extension_basic_auth_fallback(uint32_t view_id, const std::string& uri,
                                          const std::string& realm,
                                          CefRefPtr<CefAuthCallback> callback) {
  if (!callback) return false;
  auto vit = views.find(view_id);
  View* v = vit != views.end() ? vit->second : nullptr;
  if (!v || !(v->event_flags & 16)) return false;
  request_async(make_msg(WV2_BASIC_AUTH_REQUEST, view_id, 0, {uri, realm}), [callback](const Msg& reply) {
    if (reply.num(0) != 0) callback->Cancel();
    else callback->Continue(CefString(reply.str(1).c_str()), CefString(reply.str(2).c_str()));
  });
  return true;
}

static void extension_webrequest_auth_finish_ui(std::shared_ptr<PendingWebRequestAuth> pending) {
  if (!pending || !pending->callback) return;
  if (pending->cancel) {
    hlog("webrequest_auth_decision view=%u url=%s cancel=1", pending->view_id, pending->url.c_str());
    pending->callback->Cancel();
    return;
  }
  if (pending->auth_set) {
    hlog("webrequest_auth_decision view=%u url=%s source=extension user=%s",
         pending->view_id, pending->url.c_str(), pending->user.c_str());
    pending->callback->Continue(CefString(pending->user.c_str()), CefString(pending->pass.c_str()));
    return;
  }
  if (!extension_basic_auth_fallback(pending->view_id, pending->url, pending->realm, pending->callback)) {
    hlog("webrequest_auth_decision view=%u url=%s cancel=1 fallback=none", pending->view_id,
         pending->url.c_str());
    pending->callback->Cancel();
  }
}

static void extension_webrequest_auth_dispatch_ui(std::shared_ptr<PendingWebRequestAuth> pending) {
  if (!pending) return;
  struct Target { std::string key, id; };
  std::vector<Target> targets;
  auto vit = views.find(pending->view_id);
  if (vit != views.end() && vit->second) {
    View* v = vit->second;
    for (const auto& kv : v->extensions) {
      if (!kv.second.enabled) continue;
      auto it = extension_runtimes.find(extension_runtime_key(v, kv.first));
      if (it == extension_runtimes.end()) continue;
      ExtensionRuntime* rt = it->second.get();
      if (!extension_has_permission(rt, "webRequestBlocking")) continue;
      if (!extension_has_permission(rt, "webRequest") && !extension_has_permission(rt, "webRequestBlocking")) continue;
      if (!extension_host_permission_matches(rt, pending->url)) continue;
      if (rt->background_browser && rt->background_ready) targets.push_back({rt->key, rt->id});
    }
  }
  if (targets.empty()) {
    {
      std::lock_guard<std::mutex> lock(webrequest_auth_lock);
      auto it = webrequest_auth_blocks.find(pending->block_id);
      if (it == webrequest_auth_blocks.end() || pending->completed) return;
      pending->completed = true;
      webrequest_auth_blocks.erase(it);
    }
    extension_webrequest_auth_finish_ui(pending);
    return;
  }
  {
    std::lock_guard<std::mutex> lock(webrequest_auth_lock);
    auto it = webrequest_auth_blocks.find(pending->block_id);
    if (it == webrequest_auth_blocks.end() || pending->completed) return;
    pending->remaining = static_cast<int>(targets.size());
  }
  for (const auto& t : targets) {
    std::string js = "window.__wv2_ext_wr_block_event && window.__wv2_ext_wr_block_event(" +
                     json_quote(t.id) + "," + json_quote("onAuthRequired") + "," +
                     json_quote(pending->details_json) + "," + json_quote(pending->block_id) + ");";
    extension_eval_background(t.key, js);
  }
}

static bool extension_webrequest_auth_begin(uint32_t view_id, const std::string& url,
                                            const std::string& host, int port,
                                            const std::string& realm, const std::string& scheme,
                                            bool is_proxy, CefRefPtr<CefAuthCallback> callback) {
  if (!callback) return false;
  auto pending = std::make_shared<PendingWebRequestAuth>();
  pending->view_id = view_id;
  pending->callback = callback;
  pending->url = url;
  pending->host = host;
  pending->port = port;
  pending->realm = realm;
  pending->scheme = scheme;
  pending->is_proxy = is_proxy;
  pending->block_id = "auth-" + std::to_string(next_webrequest_auth_id.fetch_add(1));
  std::string base = webrequest_base_details(view_id, 0, pending->block_id, url, "GET",
                                             "main_frame", "");
  std::string auth_tail = ",\"scheme\":" + json_quote(scheme) +
      ",\"realm\":" + json_quote(realm) +
      ",\"isProxy\":" + (is_proxy ? "true" : "false") +
      ",\"challenger\":{\"host\":" + json_quote(host) +
      ",\"port\":" + std::to_string(port) + "}}";
  pending->details_json = base.substr(0, base.size() - 1) + auth_tail;
  {
    std::lock_guard<std::mutex> lock(webrequest_auth_lock);
    webrequest_auth_blocks[pending->block_id] = pending;
  }
  hlog("webrequest_auth_dispatch view=%u url=%s scheme=%s realm=%s host=%s port=%d",
       view_id, url.c_str(), scheme.c_str(), realm.c_str(), host.c_str(), port);
  CefPostTask(TID_UI, base::BindOnce(&extension_webrequest_auth_dispatch_ui, pending));
  return true;
}

static bool extension_webrequest_auth_decision(CefRefPtr<CefDictionaryValue> d) {
  if (!d) return false;
  std::string block_id = d->GetString("blockId").ToString();
  std::shared_ptr<PendingWebRequestAuth> pending;
  bool finish = false;
  {
    std::lock_guard<std::mutex> lock(webrequest_auth_lock);
    auto it = webrequest_auth_blocks.find(block_id);
    if (it == webrequest_auth_blocks.end()) return false;
    pending = it->second;
    if (pending->completed || pending->remaining < 0) return true;
    if (d->GetBool("cancel")) pending->cancel = true;
    if (d->HasKey("authCredentials")) {
      CefRefPtr<CefValue> cv = d->GetValue("authCredentials");
      if (cv && cv->GetType() == VTYPE_DICTIONARY) {
        CefRefPtr<CefDictionaryValue> cd = cv->GetDictionary();
        if (cd) {
          pending->user = cd->GetString("username").ToString();
          pending->pass = cd->GetString("password").ToString();
          pending->auth_set = true;
        }
      }
    }
    if (pending->remaining > 0) pending->remaining--;
    if (pending->remaining <= 0) {
      pending->completed = true;
      finish = true;
      webrequest_auth_blocks.erase(it);
    }
  }
  if (pending && finish)
    CefPostTask(TID_UI, base::BindOnce(&extension_webrequest_auth_finish_ui, pending));
  return true;
}

static void extension_webrequest_block_dispatch_ui(std::shared_ptr<PendingWebRequestBlock> pending) {
  if (!pending) return;
  struct Target { std::string key, id; };
  std::vector<Target> targets;
  auto vit = views.find(pending->view_id);
  if (vit != views.end() && vit->second) {
    View* v = vit->second;
    for (const auto& kv : v->extensions) {
      if (!kv.second.enabled) continue;
      auto it = extension_runtimes.find(extension_runtime_key(v, kv.first));
      if (it == extension_runtimes.end()) continue;
      ExtensionRuntime* rt = it->second.get();
      if (!extension_has_permission(rt, "webRequestBlocking")) continue;
      if (!extension_has_permission(rt, "webRequest") && !extension_has_permission(rt, "webRequestBlocking")) continue;
      if (!extension_host_permission_matches(rt, pending->url)) continue;
      if (rt->background_browser && rt->background_ready) targets.push_back({rt->key, rt->id});
    }
  }
  {
    std::lock_guard<std::mutex> lock(webrequest_block_lock);
    if (pending->completed) return;
    pending->remaining += static_cast<int>(targets.size());
  }
  for (const auto& t : targets) {
    std::string js = "window.__wv2_ext_wr_block_event && window.__wv2_ext_wr_block_event(" +
                     json_quote(t.id) + "," + json_quote(pending->event_name) + "," +
                     json_quote(pending->details_json) + "," + json_quote(pending->block_id) + ");";
    extension_eval_background(t.key, js);
  }
  if (targets.empty()) {
    bool finish = false;
    {
      std::lock_guard<std::mutex> lock(webrequest_block_lock);
      if (!pending->completed && pending->remaining <= 0) {
        pending->completed = true;
        finish = true;
      }
    }
    if (finish) CefPostTask(TID_IO, base::BindOnce(&extension_webrequest_block_io, pending));
  }
}

static void extension_webrequest_block_decision(CefRefPtr<CefDictionaryValue> d) {
  if (!d) return;
  std::string block_id = d->GetString("blockId").ToString();
  {
    std::shared_ptr<PendingWebRequestBlock> pending;
    bool finish = false;
    {
      std::lock_guard<std::mutex> lock(webrequest_block_lock);
      auto it = webrequest_blocks.find(block_id);
      if (it != webrequest_blocks.end()) {
        pending = it->second;
        if (pending->completed) return;
        if (d->GetBool("cancel")) pending->cancel = true;
        std::string redirect = d->GetString("redirectUrl").ToString();
        if (!redirect.empty()) pending->redirect_url = redirect;
        if (d->HasKey("requestHeaders")) {
          CefRefPtr<CefValue> hv = d->GetValue("requestHeaders");
          if (hv && hv->GetType() == VTYPE_LIST) {
            pending->header_mods.clear();
            pending->headers_replace = true;
            CefRefPtr<CefListValue> list = hv->GetList();
            if (list) for (size_t i = 0; i < list->GetSize(); i++) {
              CefRefPtr<CefValue> iv = list->GetValue(i);
              if (!iv || iv->GetType() != VTYPE_DICTIONARY) continue;
              CefRefPtr<CefDictionaryValue> h = iv->GetDictionary();
              if (!h) continue;
              WebRequestHeaderMod mod;
              mod.name = h->GetString("name").ToString();
              mod.value = h->GetString("value").ToString();
              if (!mod.name.empty()) pending->header_mods.push_back(mod);
            }
          }
        }
        if (pending->remaining > 0) pending->remaining--;
        if (pending->remaining <= 0) {
          pending->completed = true;
          finish = true;
          webrequest_blocks.erase(it);
        }
      }
    }
    if (pending) {
      if (finish) CefPostTask(TID_IO, base::BindOnce(&extension_webrequest_block_io, pending));
      return;
    }
  }
  if (extension_webrequest_auth_decision(d)) return;
  std::shared_ptr<PendingWebRequestResponse> resp;
  bool finish = false;
  {
    std::lock_guard<std::mutex> lock(webrequest_response_lock);
    auto it = webrequest_response_blocks.find(block_id);
    if (it == webrequest_response_blocks.end()) return;
    resp = it->second;
    if (resp->completed) return;
    if (d->GetBool("cancel")) resp->cancel = true;
    std::string redirect = d->GetString("redirectUrl").ToString();
    if (!redirect.empty()) {
      resp->redirect_url = redirect;
      resp->redirect_set = true;
    }
    if (d->HasKey("responseHeaders")) {
      CefRefPtr<CefValue> hv = d->GetValue("responseHeaders");
      if (hv && hv->GetType() == VTYPE_LIST) {
        resp->headers.clear();
        resp->headers_set = true;
        CefRefPtr<CefListValue> list = hv->GetList();
        if (list) for (size_t i = 0; i < list->GetSize(); i++) {
          CefRefPtr<CefValue> iv = list->GetValue(i);
          if (!iv || iv->GetType() != VTYPE_DICTIONARY) continue;
          CefRefPtr<CefDictionaryValue> h = iv->GetDictionary();
          if (!h) continue;
          std::string name = h->GetString("name").ToString();
          if (!name.empty()) resp->headers.insert({name, h->GetString("value").ToString()});
        }
      }
    }
    if (resp->remaining > 0) resp->remaining--;
    if (resp->remaining <= 0) {
      resp->completed = true;
      finish = true;
      webrequest_response_blocks.erase(it);
    }
  }
  if (resp && finish) {
    auto state = resp->state;
    if (state) {
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->cancel = resp->cancel;
        state->redirect_set = resp->redirect_set;
        state->redirect_url = resp->redirect_url;
        state->headers_set = resp->headers_set;
        state->headers = resp->headers;
      }
      CefPostTask(TID_IO, base::BindOnce(&webrequest_response_continue_io, state));
    }
  }
}

static void extension_webrequest_block_io(std::shared_ptr<PendingWebRequestBlock> pending) {
  if (!pending || !pending->request || !pending->callback) return;
  if (pending->cancel) {
    pending->callback->Cancel();
    return;
  }
  if (!pending->redirect_url.empty()) {
    pending->request->SetURL(pending->redirect_url);
    pending->url = pending->redirect_url;
    pending->next = nullptr;  // the request restarts at the new address, and is asked about there
  }
  if (pending->stage == 0) {
    CefRequest::HeaderMap headers;
    pending->request->GetHeaderMap(headers);
    std::string base = webrequest_base_details(pending->view_id, pending->frame_id, pending->request_id,
                                               pending->url, pending->method, pending->type, pending->initiator);
    std::string details = base.substr(0, base.size() - 1) +
        ",\"requestHeaders\":" + webrequest_headers_json(headers) + "}";
    std::string new_id = std::to_string(next_webrequest_block_id.fetch_add(1));
    {
      std::lock_guard<std::mutex> lock(webrequest_block_lock);
      pending->block_id = new_id;
      pending->event_name = "onBeforeSendHeaders";
      pending->details_json = details;
      pending->remaining = 0;
      pending->cancel = false;
      pending->redirect_url.clear();
      pending->header_mods.clear();
      pending->headers_replace = false;
      pending->completed = false;
      pending->stage = 1;
      webrequest_blocks[new_id] = pending;
    }
    CefPostTask(TID_UI, base::BindOnce(&extension_webrequest_block_dispatch_ui, pending));
    return;
  }
  if (pending->headers_replace) {
    CefRequest::HeaderMap existing;
    pending->request->GetHeaderMap(existing);
    CefRequest::HeaderMap final_map;
    std::set<std::string> mod_names;
    for (const auto& mod : pending->header_mods) {
      std::string lower = dnr_lower(mod.name);
      mod_names.insert(lower);
      if (!mod.remove) final_map.insert({mod.name, mod.value});
    }
    for (const auto& h : existing) {
      if (!mod_names.count(dnr_lower(h.first.ToString()))) final_map.insert(h);
    }
    pending->request->SetHeaderMap(final_map);
  }
  {
    CefRequest::HeaderMap final_headers;
    pending->request->GetHeaderMap(final_headers);
    std::string url = pending->request->GetURL().ToString();
    std::string base = webrequest_base_details(pending->view_id, pending->frame_id, pending->request_id,
                                               url, pending->method, pending->type, pending->initiator);
    std::string details = base.substr(0, base.size() - 1) +
        ",\"requestHeaders\":" + webrequest_headers_json(final_headers) + "}";
    extension_webrequest_dispatch(pending->view_id, "onSendHeaders", details);
  }
  if (pending->next) {
    switch (pending->next->OnBeforeResourceLoad(pending->browser, pending->frame, pending->request,
                                                 pending->callback)) {
      case RV_CANCEL: pending->callback->Cancel(); return;
      case RV_CONTINUE_ASYNC: return;  // it continues the request itself
      default: break;
    }
  }
  pending->callback->Continue();
}

static std::mutex dnr_allow_all_lock;
static std::map<uint32_t, std::map<std::string, int>> dnr_allow_all_frames;

static void dnr_record_allow_all(uint32_t view_id, const std::string& url, int priority) {
  if (url.empty()) return;
  std::lock_guard<std::mutex> lock(dnr_allow_all_lock);
  auto& frames = dnr_allow_all_frames[view_id];
  auto it = frames.find(url);
  if (it == frames.end() || priority > it->second) frames[url] = priority;
}

static int dnr_get_allow_priority(uint32_t view_id, const std::string& url) {
  if (url.empty()) return -1;
  std::lock_guard<std::mutex> lock(dnr_allow_all_lock);
  auto vit = dnr_allow_all_frames.find(view_id);
  if (vit == dnr_allow_all_frames.end()) return -1;
  auto it = vit->second.find(url);
  return it == vit->second.end() ? -1 : it->second;
}

static void dnr_clear_allow_all() {
  std::lock_guard<std::mutex> lock(dnr_allow_all_lock);
  dnr_allow_all_frames.clear();
}

static std::vector<DnrHeaderOp> dnr_response_header_ops(const std::vector<DnrRule>& rules,
                                                        const std::string& url, const std::string& method,
                                                        const std::string& resource_type,
                                                        const std::string& initiator,
                                                        int allow_priority) {
  std::vector<DnrHeaderOp> ops;
  for (const auto& rule : rules) {
    if (!dnr_rule_matches(rule, url, method, resource_type, initiator)) continue;
    if (rule.action == "allow") break;
    if (rule.action == "allowAllRequests") {
      if (resource_type == "main_frame" || resource_type == "sub_frame") break;
      continue;
    }
    if (allow_priority >= 0 && rule.priority <= allow_priority) continue;
    if (rule.action == "modifyHeaders") {
      for (const auto& op : rule.response_headers) ops.push_back(op);
    }
  }
  return ops;
}

static void dnr_apply_header_ops(CefResponse::HeaderMap& headers, const std::vector<DnrHeaderOp>& ops) {
  for (const auto& op : ops) {
    std::string lower = dnr_lower(op.name);
    for (auto it = headers.begin(); it != headers.end();) {
      if (dnr_lower(it->first.ToString()) == lower) it = headers.erase(it);
      else ++it;
    }
    if (op.operation == "remove") continue;
    headers.insert({op.name, op.value});
  }
}

class HeaderModifyResourceHandler : public CefResourceHandler {
 public:
  HeaderModifyResourceHandler(CefRefPtr<CefResourceHandler> inner, std::vector<DnrHeaderOp> ops)
      : inner_(std::move(inner)), ops_(std::move(ops)) {}
  bool Open(CefRefPtr<CefRequest> request, bool& handle_request,
            CefRefPtr<CefCallback> callback) override {
    return inner_ ? inner_->Open(request, handle_request, callback) : false;
  }
  void GetResponseHeaders(CefRefPtr<CefResponse> response, int64_t& length,
                          CefString& redirect) override {
    if (!inner_) return;
    inner_->GetResponseHeaders(response, length, redirect);
    if (!ops_.empty()) {
      CefResponse::HeaderMap headers;
      response->GetHeaderMap(headers);
      dnr_apply_header_ops(headers, ops_);
      response->SetHeaderMap(headers);
    }
  }
  bool Read(void* data_out, int bytes_to_read, int& bytes_read,
            CefRefPtr<CefResourceReadCallback> callback) override {
    return inner_ ? inner_->Read(data_out, bytes_to_read, bytes_read, callback) : false;
  }
  bool Skip(int64_t bytes_to_skip, int64_t& bytes_skipped,
            CefRefPtr<CefResourceSkipCallback> callback) override {
    if (!inner_) { bytes_skipped = -2; return false; }
    return inner_->Skip(bytes_to_skip, bytes_skipped, callback);
  }
  void Cancel() override { if (inner_) inner_->Cancel(); }
 private:
  CefRefPtr<CefResourceHandler> inner_;
  std::vector<DnrHeaderOp> ops_;
  IMPLEMENT_REFCOUNTING(HeaderModifyResourceHandler);
};

struct ProxyRangeSpec {
  int64_t start = 0;
  int64_t end = -1;  // -1 means open-ended
};
static std::vector<ProxyRangeSpec> parse_multi_range_header(const std::string& value) {
  std::vector<ProxyRangeSpec> out;
  std::string v = value;
  size_t a = v.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return out;
  size_t b = v.find_last_not_of(" \t\r\n");
  v = v.substr(a, b - a + 1);
  std::string lower = dnr_lower(v);
  if (lower.rfind("bytes=", 0) != 0) return out;
  v = v.substr(6);
  size_t pos = 0;
  while (pos <= v.size()) {
    size_t comma = v.find(',', pos);
    std::string part = v.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
    size_t pa = part.find_first_not_of(" \t");
    size_t pb = part.find_last_not_of(" \t");
    if (pa == std::string::npos) return {};
    part = part.substr(pa, pb - pa + 1);
    size_t dash = part.find('-');
    if (dash == std::string::npos || dash == 0) return {};
    std::string left = part.substr(0, dash);
    std::string right = part.substr(dash + 1);
    char* endp = nullptr;
    long long start = strtoll(left.c_str(), &endp, 10);
    if (endp == left.c_str() || *endp != '\0' || start < 0) return {};
    int64_t end = -1;
    if (!right.empty()) {
      char* endp2 = nullptr;
      long long e = strtoll(right.c_str(), &endp2, 10);
      if (endp2 == right.c_str() || *endp2 != '\0' || e < start) return {};
      end = static_cast<int64_t>(e);
    }
    ProxyRangeSpec spec;
    spec.start = static_cast<int64_t>(start);
    spec.end = end;
    out.push_back(spec);
    if (comma == std::string::npos) break;
    pos = comma + 1;
  }
  if (out.size() < 2) return {};
  return out;
}

struct ProxySynthOutputSegment {
  bool file = false;
  std::string bytes;
  int64_t file_offset = 0;
  int64_t length = 0;
};

class DnrNetworkProxyResourceHandler : public CefResourceHandler,
                                       public CefURLRequestClient {
 public:
  DnrNetworkProxyResourceHandler(CefRefPtr<CefRequest> request, std::vector<DnrHeaderOp> ops,
                                 CefRefPtr<CefRequestContext> context, uint32_t view_id)
      : request_(std::move(request)), ops_(std::move(ops)), context_(std::move(context)),
        view_id_(view_id) {}
  ~DnrNetworkProxyResourceHandler() override {
    if (synth_temp_fd_ >= 0) {
      close(synth_temp_fd_);
      synth_temp_fd_ = -1;
    }
  }
  bool Open(CefRefPtr<CefRequest> request, bool& handle_request,
            CefRefPtr<CefCallback> callback) override {
    handle_request = false;
    if (!request) {
      failed_ = true;
      done_ = true;
      headers_started_ = true;
      callback->Continue();
      return true;
    }
    {
      std::lock_guard<std::mutex> lock(lock_);
      open_cb_ = callback;
    }
    CefRefPtr<CefRequest> copy = CefRequest::Create();
    copy->SetURL(request->GetURL());
    copy->SetMethod(request->GetMethod());
    CefRequest::HeaderMap headers;
    request->GetHeaderMap(headers);
    for (const auto& h : headers) {
      if (dnr_lower(h.first.ToString()) == "range")
        request_multi_ranges_ = parse_multi_range_header(h.second.ToString());
    }
    if (request_multi_ranges_.size() >= 2) {
      // Multi-range responses are synthesized by this proxy from a full
      // upstream body. Strip Range upstream so compressed full responses are
      // decoded reliably by CefURLRequest and every requested part is available.
      CefRequest::HeaderMap filtered;
      for (const auto& h : headers) {
        if (dnr_lower(h.first.ToString()) == "range") continue;
        filtered.insert(h);
      }
      copy->SetHeaderMap(filtered);
    } else {
      copy->SetHeaderMap(headers);
    }
    if (CefRefPtr<CefPostData> post = request->GetPostData()) copy->SetPostData(post);
    copy->SetFlags(request->GetFlags() | UR_FLAG_ALLOW_STORED_CREDENTIALS | UR_FLAG_STOP_ON_REDIRECT);
    CefRefPtr<DnrNetworkProxyResourceHandler> self(this);
    CefRefPtr<CefRequestContext> ctx = context_;
    CefPostTask(TID_UI, base::BindOnce([](CefRefPtr<DnrNetworkProxyResourceHandler> self,
                                           CefRefPtr<CefRequest> req_copy,
                                           CefRefPtr<CefRequestContext> req_ctx) {
      CefRefPtr<CefURLRequest> req = CefURLRequest::Create(req_copy, self, req_ctx);
      bool failed = false;
      CefRefPtr<CefCallback> cb;
      {
        std::lock_guard<std::mutex> lock(self->lock_);
        self->url_request_ = req;
        failed = !req;
        if (failed) {
          self->failed_ = true;
          self->done_ = true;
          self->headers_started_ = true;
          cb = self->open_cb_;
          self->open_cb_ = nullptr;
        }
      }
      if (failed && cb) cb->Continue();
    }, self, copy, ctx));
    return true;
  }
  void GetResponseHeaders(CefRefPtr<CefResponse> response, int64_t& length,
                          CefString& redirect) override {
    std::lock_guard<std::mutex> lock(lock_);
    if (!redirect_url_.empty())
      hlog("proxy_redirect url=%s -> %s status=%d", request_ ? request_->GetURL().ToString().c_str() : "",
           redirect_url_.c_str(), status_);
    if (failed_ || !response) {
      if (response) {
        response->SetStatus(502);
        response->SetStatusText("Proxy Fetch Failed");
        response->SetMimeType("text/plain");
      }
      length = 0;
      return;
    }
    CefResponse::HeaderMap headers = headers_;
    dnr_apply_header_ops(headers, ops_);
    for (auto it = headers.begin(); it != headers.end();) {
      std::string k = dnr_lower(it->first.ToString());
      if (k == "content-encoding" || k == "content-length" || k == "transfer-encoding")
        it = headers.erase(it);
      else
        ++it;
    }
    response->SetStatus(status_);
    response->SetStatusText(status_text_);
    response->SetMimeType(mime_);
    if (!redirect_url_.empty()) {
      for (auto it = headers.begin(); it != headers.end();) {
        if (dnr_lower(it->first.ToString()) == "location") it = headers.erase(it);
        else ++it;
      }
      headers.insert({"Location", redirect_url_});
      response->SetHeaderMap(headers);
      redirect = redirect_url_;
      length = 0;
      return;
    }
    response->SetHeaderMap(headers);
    // -1 means unknown length: the body is streamed through Read() until it
    // reports completion, rather than buffered until OnRequestComplete.
    length = -1;
  }
  bool Read(void* out, int size, int& read, CefRefPtr<CefResourceReadCallback> callback) override {
    std::lock_guard<std::mutex> lock(lock_);
    int copied = SynthCopyOutputLocked(out, size);
    if (copied > 0) {
      read = copied;
      return true;
    }
    if (done_) {
      if (stream_failed_) { read = -2; return false; }
      read = 0;
      return false;
    }
    if (!callback) { read = 0; return true; }
    pending_cb_ = callback;
    pending_out_ = out;
    pending_size_ = size;
    read = 0;
    return true;
  }
  bool Skip(int64_t bytes_to_skip, int64_t& bytes_skipped,
            CefRefPtr<CefResourceSkipCallback> callback) override {
    std::lock_guard<std::mutex> lock(lock_);
    hlog("proxy_skip url=%s bytes=%lld range_start=%lld buffered=%zu done=%d",
         request_ ? request_->GetURL().ToString().c_str() : "", (long long)bytes_to_skip,
         (long long)content_range_start_,
         body_.size() > offset_ ? body_.size() - offset_ : 0, done_ ? 1 : 0);
    if (bytes_to_skip < 0 || bytes_to_skip < content_range_start_) {
      bytes_skipped = -2;
      return false;
    }
    if (failed_ && !headers_started_) { bytes_skipped = -2; return false; }
    int64_t within = bytes_to_skip - content_range_start_;
    if (within == 0) { bytes_skipped = bytes_to_skip; return true; }
    size_t avail = body_.size() > offset_ ? body_.size() - offset_ : 0;
    int64_t consume = std::min<int64_t>(within, static_cast<int64_t>(avail));
    offset_ += static_cast<size_t>(consume);
    if (offset_ >= body_.size()) {
      body_.clear();
      offset_ = 0;
    } else if (offset_ > 256u * 1024u) {
      body_.erase(0, offset_);
      offset_ = 0;
    }
    within -= consume;
    if (within == 0) { bytes_skipped = bytes_to_skip; return true; }
    if (done_) {
      bytes_skipped = stream_failed_ ? -2 : 0;
      return false;
    }
    if (!callback) { bytes_skipped = -2; return false; }
    pending_skip_cb_ = callback;
    skip_remaining_ = within;
    skip_report_total_ = bytes_to_skip;
    skip_failed_ = false;
    bytes_skipped = 0;
    return true;
  }
  void Cancel() override {
    bool post_skip = false;
    {
      std::lock_guard<std::mutex> lock(lock_);
      done_ = true;
      synth_out_segments_active_ = false;
      synth_out_segs_.clear();
      if (synth_temp_fd_ >= 0) {
        close(synth_temp_fd_);
        synth_temp_fd_ = -1;
      }
      if (pending_skip_cb_ && skip_remaining_ > 0) skip_failed_ = true;
      if (pending_skip_cb_ && !deliver_skip_scheduled_) {
        deliver_skip_scheduled_ = true;
        post_skip = true;
      }
    }
    CefRefPtr<CefURLRequest> req;
    {
      std::lock_guard<std::mutex> lock(lock_);
      req = url_request_;
    }
    if (req) req->Cancel();
    ScheduleDeliverRead();
    if (post_skip) PostDeliverSkip();
    CefRefPtr<DnrNetworkProxyResourceHandler> self(this);
    CefPostTask(TID_UI, base::BindOnce([](CefRefPtr<DnrNetworkProxyResourceHandler> self) {
      CefRefPtr<CefURLRequest> req;
      {
        std::lock_guard<std::mutex> lock(self->lock_);
        req = self->url_request_;
      }
      if (req) req->Cancel();
    }, self));
  }
  // CefURLRequestClient
  void OnRequestComplete(CefRefPtr<CefURLRequest> request) override {
    CefRefPtr<CefCallback> cb;
    bool post = false, post_skip = false;
    {
      std::lock_guard<std::mutex> lock(lock_);
      bool ok = request && (request->GetRequestStatus() == UR_SUCCESS ||
                            (request->GetRequestStatus() == UR_CANCELED && request->GetResponse()));
      if (!ok && request)
        hlog("proxy_request_failed url=%s status=%d error=%d response=%d",
             request_ ? request_->GetURL().ToString().c_str() : "",
             (int)request->GetRequestStatus(), (int)request->GetRequestError(),
             request->GetResponse() ? 1 : 0);
      CaptureHeadersLocked(request, true);
      if (!ok && !failed_ && redirect_url_.empty()) stream_failed_ = true;
      if (synth_multipart_ && synth_mode_ == 2 && !synth_done_ && ok && !failed_ &&
          redirect_url_.empty())
        SynthFinalizeBufferedLocked();
      if (synth_multipart_ && synth_mode_ == 1 && !synth_done_ && !failed_ &&
          redirect_url_.empty())
        stream_failed_ = true;
      done_ = true;
      cb = open_cb_;
      open_cb_ = nullptr;
      if (pending_cb_ && !deliver_scheduled_) {
        deliver_scheduled_ = true;
        post = true;
      }
      if (pending_skip_cb_) {
        if (skip_remaining_ > 0) skip_failed_ = true;
        if (!deliver_skip_scheduled_) {
          deliver_skip_scheduled_ = true;
          post_skip = true;
        }
      }
    }
    if (cb) cb->Continue();
    if (post) PostDeliverRead();
    if (post_skip) PostDeliverSkip();
  }
  void OnUploadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
  void OnDownloadProgress(CefRefPtr<CefURLRequest> request, int64_t, int64_t) override {
    CefRefPtr<CefCallback> cb;
    {
      std::lock_guard<std::mutex> lock(lock_);
      if (headers_started_) return;
      CaptureHeadersLocked(request, false);
      if (headers_started_) {
        cb = open_cb_;
        open_cb_ = nullptr;
      }
    }
    if (cb) cb->Continue();
  }
  void OnDownloadData(CefRefPtr<CefURLRequest> request, const void* data, size_t length) override {
    if (!data || !length) return;
    CefRefPtr<CefCallback> cb;
    bool post = false, post_skip = false;
    {
      std::lock_guard<std::mutex> lock(lock_);
      if (!headers_started_) {
        CaptureHeadersLocked(request, false);
        if (headers_started_) {
          cb = open_cb_;
          open_cb_ = nullptr;
        }
      }
      const char* p = static_cast<const char*>(data);
      size_t len = length;
      if (synth_multipart_) {
        SynthProcessLocked(p, len);
      } else {
        if (pending_skip_cb_ && skip_remaining_ > 0) {
          size_t take = static_cast<size_t>(std::min<int64_t>(skip_remaining_,
                                                              static_cast<int64_t>(len)));
          skip_remaining_ -= static_cast<int64_t>(take);
          p += take;
          len -= take;
          if (skip_remaining_ == 0 && !deliver_skip_scheduled_) {
            deliver_skip_scheduled_ = true;
            post_skip = true;
          }
        }
        if (len > 0) body_.append(p, len);
      }
      if (pending_cb_ && !deliver_scheduled_ && offset_ < body_.size()) {
        deliver_scheduled_ = true;
        post = true;
      }
    }
    if (cb) cb->Continue();
    if (post) PostDeliverRead();
    if (post_skip) PostDeliverSkip();
  }
  bool GetAuthCredentials(bool is_proxy, const CefString& host, int port,
                          const CefString& realm, const CefString& scheme,
                          CefRefPtr<CefAuthCallback> callback) override {
    if (!callback) return false;
    std::string uri = request_ ? request_->GetURL().ToString() : "";
    if (uri.empty())
      uri = scheme.ToString() + "://" + host.ToString() + ":" + std::to_string(port) + "/";
    return extension_webrequest_auth_begin(view_id_, uri, host.ToString(), port,
                                           realm.ToString(), scheme.ToString(), is_proxy, callback);
  }
 private:
  void CaptureHeadersLocked(CefRefPtr<CefURLRequest> request, bool complete) {
    if (headers_started_) return;
    CefRefPtr<CefResponse> resp = request ? request->GetResponse() : nullptr;
    if (!resp) {
      if (complete) {
        failed_ = true;
        headers_started_ = true;
      }
      return;
    }
    int status = resp->GetStatus();
    if (status == 0 && !complete) return;
    status_ = status;
    if (status_ == 0 && complete) failed_ = true;
    status_text_ = resp->GetStatusText().ToString();
    mime_ = resp->GetMimeType().ToString();
    resp->GetHeaderMap(headers_);
    // CefResponse::GetMimeType() strips parameters (for example the boundary
    // of multipart/byteranges). Preserve the raw Content-Type header value so
    // the CEF resource loader rebuilds the response with the parameters intact.
    {
      std::string full_ct;
      for (const auto& h : headers_) {
        if (dnr_lower(h.first.ToString()) == "content-type") {
          full_ct = h.second.ToString();
          break;
        }
      }
      if (full_ct.empty()) full_ct = resp->GetHeaderByName("Content-Type").ToString();
      if (!full_ct.empty()) mime_ = full_ct;
    }
    content_range_start_ = 0;
    if (status_ == 206) {
      for (const auto& h : headers_) {
        if (dnr_lower(h.first.ToString()) == "content-range") {
          std::string v = h.second.ToString();
          size_t pos = dnr_lower(v).find("bytes");
          if (pos != std::string::npos) {
            pos += 5;
            while (pos < v.size() && (v[pos] == ' ' || v[pos] == '\t')) pos++;
            size_t dash = v.find('-', pos);
            if (dash != std::string::npos && dash > pos) {
              std::string num = v.substr(pos, dash - pos);
              char* end = nullptr;
              long long n = strtoll(num.c_str(), &end, 10);
              if (end != num.c_str() && n >= 0) content_range_start_ = static_cast<int64_t>(n);
            }
          }
          break;
        }
      }
    }
    MaybeConfigureSynthMultipartLocked();
    if (status_ >= 300 && status_ < 400) {
      std::string location;
      for (const auto& h : headers_) {
        if (dnr_lower(h.first.ToString()) == "location") {
          location = h.second.ToString();
          break;
        }
      }
      if (!location.empty()) {
        if (location.rfind("http://", 0) != 0 && location.rfind("https://", 0) != 0) {
          std::string base = request_ ? request_->GetURL().ToString() : "";
          size_t scheme_pos = base.find("://");
          size_t slash_pos = scheme_pos == std::string::npos ? std::string::npos
                                                            : base.find('/', scheme_pos + 3);
          std::string origin = slash_pos == std::string::npos ? base : base.substr(0, slash_pos);
          if (location[0] == '/') location = origin + location;
          else {
            std::string dir = slash_pos == std::string::npos ? base : base.substr(0, slash_pos);
            location = dir + "/" + location;
          }
        }
        redirect_url_ = location;
      }
    }
    headers_started_ = true;
  }
  static const char* SynthBoundary() { return "WV2PROXYBOUNDARY"; }
  void MaybeConfigureSynthMultipartLocked() {
    if (status_ != 200 || request_multi_ranges_.size() < 2) return;
    bool encoded = false;
    int64_t total = -1;
    for (const auto& h : headers_) {
      std::string k = dnr_lower(h.first.ToString());
      std::string v = h.second.ToString();
      if (k == "content-encoding") {
        std::string lv = dnr_lower(v);
        if (!lv.empty() && lv != "identity") encoded = true;
      } else if (k == "content-length") {
        char* end = nullptr;
        long long n = strtoll(v.c_str(), &end, 10);
        if (end != v.c_str() && n > 0) total = static_cast<int64_t>(n);
      }
    }
    // Chromium's URLRequest delivers an already-decoded body for compressed
    // responses while leaving the encoded Content-Length header in place, so
    // the decoded total is only known after buffering the complete stream.
    if (encoded) total = -1;
    int mode = 0;
    std::vector<ProxyRangeSpec> resolved;
    if (total <= 0) {
      // Unknown upstream length: buffer the stream so open-ended ranges can be
      // resolved against the final total length.
      mode = 2;
      resolved = request_multi_ranges_;
    } else {
      for (const auto& spec : request_multi_ranges_) {
        if (spec.start < 0 || spec.start >= total) continue;
        int64_t end = spec.end >= 0 ? std::min<int64_t>(spec.end, total - 1) : total - 1;
        if (end < spec.start) continue;
        ProxyRangeSpec r;
        r.start = spec.start;
        r.end = end;
        resolved.push_back(r);
      }
      if (resolved.empty()) return;
      std::sort(resolved.begin(), resolved.end(), [](const ProxyRangeSpec& a, const ProxyRangeSpec& b) {
        return a.start < b.start;
      });
      bool overlap = false;
      for (size_t i = 1; i < resolved.size(); i++) {
        if (resolved[i].start <= resolved[i - 1].end) { overlap = true; break; }
      }
      // Overlapping ranges require random access, so buffer the upstream body.
      mode = overlap ? 2 : 1;
    }
    synth_multipart_ = true;
    synth_mode_ = mode;
    synth_total_ = total;
    synth_parts_ = std::move(resolved);
    synth_mime_ = mime_.empty() ? "application/octet-stream" : mime_;
    synth_in_pos_ = 0;
    synth_part_index_ = 0;
    synth_phase_ = 0;
    synth_part_remaining_ = 0;
    synth_done_ = false;
    synth_buffer_overflow_ = false;
    synth_input_buffer_.clear();
    synth_input_buffer_.shrink_to_fit();
    synth_buffered_bytes_ = 0;
    synth_spooled_ = false;
    if (synth_temp_fd_ >= 0) { close(synth_temp_fd_); synth_temp_fd_ = -1; }
    synth_out_segs_.clear();
    synth_out_seg_index_ = 0;
    synth_out_seg_pos_ = 0;
    synth_out_segments_active_ = false;
    status_ = 206;
    status_text_ = "Partial Content";
    mime_ = std::string("multipart/byteranges; boundary=") + SynthBoundary();
    for (auto it = headers_.begin(); it != headers_.end();) {
      if (dnr_lower(it->first.ToString()) == "content-type") it = headers_.erase(it);
      else ++it;
    }
    headers_.insert({"Content-Type", mime_});
    hlog("proxy_multipart_synth url=%s total=%lld parts=%zu boundary=%s mode=%s encoded=%d",
         request_ ? request_->GetURL().ToString().c_str() : "", (long long)synth_total_,
         synth_parts_.size(), SynthBoundary(), mode == 1 ? "stream" : "buffered",
         encoded ? 1 : 0);
  }
  void SynthProcessLocked(const char* data, size_t len) {
    if (synth_mode_ == 2) {
      const size_t memory_limit = 4u * 1024u * 1024u;
      if (!synth_spooled_) {
        if (synth_input_buffer_.size() + len <= memory_limit) {
          synth_input_buffer_.append(data, len);
          synth_buffered_bytes_ += static_cast<int64_t>(len);
          return;
        }
        std::string dir = g_cache_root.empty() ? "/tmp" : g_cache_root;
        std::string tmpl = dir + "/wv2-multipart-XXXXXX";
        std::vector<char> path_buf(tmpl.begin(), tmpl.end());
        path_buf.push_back('\0');
        int fd = mkstemp(path_buf.data());
        if (fd < 0) {
          synth_buffer_overflow_ = true;
          return;
        }
        unlink(path_buf.data());
        size_t written = 0;
        while (written < synth_input_buffer_.size()) {
          ssize_t w = write(fd, synth_input_buffer_.data() + written,
                            synth_input_buffer_.size() - written);
          if (w <= 0) {
            close(fd);
            synth_buffer_overflow_ = true;
            return;
          }
          written += static_cast<size_t>(w);
        }
        synth_temp_fd_ = fd;
        synth_spooled_ = true;
        synth_input_buffer_.clear();
        synth_input_buffer_.shrink_to_fit();
        hlog("proxy_multipart_spool url=%s size=%lld memory_limit=%zu",
             request_ ? request_->GetURL().ToString().c_str() : "",
             (long long)synth_buffered_bytes_, memory_limit);
      }
      const char* p = data;
      size_t remaining = len;
      while (remaining > 0) {
        ssize_t w = write(synth_temp_fd_, p, remaining);
        if (w <= 0) {
          synth_buffer_overflow_ = true;
          return;
        }
        p += w;
        remaining -= static_cast<size_t>(w);
      }
      synth_buffered_bytes_ += static_cast<int64_t>(len);
      return;
    }
    size_t off = 0;
    while (off < len && !synth_done_) {
      if (synth_phase_ == 0) {
        if (synth_part_index_ >= synth_parts_.size()) { synth_done_ = true; break; }
        const ProxyRangeSpec& part = synth_parts_[synth_part_index_];
        std::string hdr = std::string("--") + SynthBoundary() + "\r\n";
        if (!synth_mime_.empty()) hdr += "Content-Type: " + synth_mime_ + "\r\n";
        hdr += "Content-Range: bytes " + std::to_string(part.start) + "-" +
               std::to_string(part.end) + "/" + std::to_string(synth_total_) + "\r\n\r\n";
        body_.append(hdr);
        synth_part_remaining_ = part.end - part.start + 1;
        synth_phase_ = 1;
        continue;
      }
      const ProxyRangeSpec& part = synth_parts_[synth_part_index_];
      if (synth_in_pos_ < part.start) {
        int64_t skip = std::min<int64_t>(part.start - synth_in_pos_,
                                         static_cast<int64_t>(len - off));
        synth_in_pos_ += skip;
        off += static_cast<size_t>(skip);
        continue;
      }
      int64_t take = std::min<int64_t>(synth_part_remaining_,
                                       static_cast<int64_t>(len - off));
      if (take > 0) {
        body_.append(data + off, static_cast<size_t>(take));
        off += static_cast<size_t>(take);
        synth_in_pos_ += take;
        synth_part_remaining_ -= take;
      }
      if (synth_part_remaining_ == 0) {
        body_.append("\r\n");
        synth_part_index_++;
        if (synth_part_index_ >= synth_parts_.size()) {
          body_.append(std::string("--") + SynthBoundary() + "--\r\n");
          synth_done_ = true;
        } else {
          synth_phase_ = 0;
        }
      } else if (off >= len) {
        break;
      }
    }
  }
  void SynthFinalizeBufferedLocked() {
    if (!synth_multipart_ || synth_mode_ != 2 || synth_done_) return;
    if (synth_buffer_overflow_) { stream_failed_ = true; return; }
    int64_t buffered_size = synth_spooled_ ? synth_buffered_bytes_
                                           : static_cast<int64_t>(synth_input_buffer_.size());
    int64_t total = synth_total_ > 0 ? synth_total_ : buffered_size;
    if (total <= 0) { stream_failed_ = true; return; }
    if (synth_total_ > 0 && buffered_size < synth_total_) {
      stream_failed_ = true;
      return;
    }
    std::vector<ProxyRangeSpec> resolved;
    if (synth_total_ > 0) {
      resolved = synth_parts_;
    } else {
      for (const auto& spec : synth_parts_) {
        if (spec.start < 0 || spec.start >= total) continue;
        int64_t end = spec.end >= 0 ? std::min<int64_t>(spec.end, total - 1) : total - 1;
        if (end < spec.start) continue;
        ProxyRangeSpec r;
        r.start = spec.start;
        r.end = end;
        resolved.push_back(r);
      }
      std::sort(resolved.begin(), resolved.end(), [](const ProxyRangeSpec& a, const ProxyRangeSpec& b) {
        return a.start < b.start;
      });
    }
    if (resolved.empty()) { stream_failed_ = true; return; }
    if (!synth_spooled_) {
      std::string out;
      for (const auto& part : resolved) {
        out += std::string("--") + SynthBoundary() + "\r\n";
        if (!synth_mime_.empty()) out += "Content-Type: " + synth_mime_ + "\r\n";
        out += "Content-Range: bytes " + std::to_string(part.start) + "-" +
               std::to_string(part.end) + "/" + std::to_string(total) + "\r\n\r\n";
        if (part.start < static_cast<int64_t>(synth_input_buffer_.size())) {
          size_t avail = static_cast<size_t>(std::min<int64_t>(
              part.end - part.start + 1,
              static_cast<int64_t>(synth_input_buffer_.size()) - part.start));
          out.append(synth_input_buffer_, static_cast<size_t>(part.start), avail);
        }
        out += "\r\n";
      }
      out += std::string("--") + SynthBoundary() + "--\r\n";
      body_.append(out);
      synth_input_buffer_.clear();
    } else {
      synth_out_segs_.clear();
      for (const auto& part : resolved) {
        std::string hdr = std::string("--") + SynthBoundary() + "\r\n";
        if (!synth_mime_.empty()) hdr += "Content-Type: " + synth_mime_ + "\r\n";
        hdr += "Content-Range: bytes " + std::to_string(part.start) + "-" +
               std::to_string(part.end) + "/" + std::to_string(total) + "\r\n\r\n";
        ProxySynthOutputSegment hs;
        hs.bytes = std::move(hdr);
        synth_out_segs_.push_back(std::move(hs));
        if (part.start < buffered_size) {
          ProxySynthOutputSegment ds;
          ds.file = true;
          ds.file_offset = part.start;
          ds.length = std::min<int64_t>(part.end - part.start + 1, buffered_size - part.start);
          synth_out_segs_.push_back(std::move(ds));
        }
        ProxySynthOutputSegment crlf;
        crlf.bytes = "\r\n";
        synth_out_segs_.push_back(std::move(crlf));
      }
      ProxySynthOutputSegment closing;
      closing.bytes = std::string("--") + SynthBoundary() + "--\r\n";
      synth_out_segs_.push_back(std::move(closing));
      synth_out_seg_index_ = 0;
      synth_out_seg_pos_ = 0;
      synth_out_segments_active_ = true;
      hlog("proxy_multipart_spool_finalize url=%s total=%lld parts=%zu segments=%zu",
           request_ ? request_->GetURL().ToString().c_str() : "", (long long)total,
           resolved.size(), synth_out_segs_.size());
    }
    synth_done_ = true;
    synth_total_ = total;
    hlog("proxy_multipart_synth_done url=%s total=%lld parts=%zu",
         request_ ? request_->GetURL().ToString().c_str() : "", (long long)total,
         resolved.size());
  }
  int SynthCopyOutputLocked(void* out, int cap) {
    if (!out || cap <= 0) return 0;
    char* dst = static_cast<char*>(out);
    int total = 0;
    while (total < cap) {
      if (offset_ < body_.size()) {
        size_t avail = body_.size() - offset_;
        int n = static_cast<int>(std::min<size_t>(static_cast<size_t>(cap - total), avail));
        memcpy(dst + total, body_.data() + offset_, n);
        offset_ += n;
        total += n;
        if (offset_ >= body_.size()) {
          body_.clear();
          offset_ = 0;
        } else if (offset_ > 256u * 1024u) {
          body_.erase(0, offset_);
          offset_ = 0;
        }
        if (!synth_out_segments_active_) continue;
      }
      if (!synth_out_segments_active_) break;
      if (synth_out_seg_index_ >= synth_out_segs_.size()) {
        synth_out_segments_active_ = false;
        synth_out_segs_.clear();
        if (synth_temp_fd_ >= 0) { close(synth_temp_fd_); synth_temp_fd_ = -1; }
        break;
      }
      const ProxySynthOutputSegment& seg = synth_out_segs_[synth_out_seg_index_];
      if (!seg.file) {
        if (synth_out_seg_pos_ >= static_cast<int64_t>(seg.bytes.size())) {
          synth_out_seg_index_++;
          synth_out_seg_pos_ = 0;
          continue;
        }
        size_t avail = seg.bytes.size() - static_cast<size_t>(synth_out_seg_pos_);
        int n = static_cast<int>(std::min<size_t>(static_cast<size_t>(cap - total), avail));
        memcpy(dst + total, seg.bytes.data() + synth_out_seg_pos_, n);
        synth_out_seg_pos_ += n;
        total += n;
        if (synth_out_seg_pos_ >= static_cast<int64_t>(seg.bytes.size())) {
          synth_out_seg_index_++;
          synth_out_seg_pos_ = 0;
        }
      } else {
        int64_t remaining = seg.length - synth_out_seg_pos_;
        if (remaining <= 0) {
          synth_out_seg_index_++;
          synth_out_seg_pos_ = 0;
          continue;
        }
        int n = static_cast<int>(std::min<int64_t>(cap - total, remaining));
        ssize_t got = pread(synth_temp_fd_, dst + total, n, seg.file_offset + synth_out_seg_pos_);
        if (got <= 0) {
          stream_failed_ = true;
          break;
        }
        synth_out_seg_pos_ += got;
        total += static_cast<int>(got);
        if (synth_out_seg_pos_ >= seg.length) {
          synth_out_seg_index_++;
          synth_out_seg_pos_ = 0;
        }
      }
    }
    if (synth_out_segments_active_ && synth_out_seg_index_ >= synth_out_segs_.size()) {
      synth_out_segments_active_ = false;
      synth_out_segs_.clear();
      if (synth_temp_fd_ >= 0) { close(synth_temp_fd_); synth_temp_fd_ = -1; }
    }
    return total;
  }
  void PostDeliverRead() {
    CefRefPtr<DnrNetworkProxyResourceHandler> self(this);
    CefPostTask(TID_IO, base::BindOnce([](CefRefPtr<DnrNetworkProxyResourceHandler> self) {
      self->DeliverReadOnIO();
    }, self));
  }
  void PostDeliverSkip() {
    CefRefPtr<DnrNetworkProxyResourceHandler> self(this);
    CefPostTask(TID_IO, base::BindOnce([](CefRefPtr<DnrNetworkProxyResourceHandler> self) {
      self->DeliverSkipOnIO();
    }, self));
  }
  void DeliverSkipOnIO() {
    CefRefPtr<CefResourceSkipCallback> cb;
    int64_t reported = 0;
    {
      std::lock_guard<std::mutex> lock(lock_);
      deliver_skip_scheduled_ = false;
      if (!pending_skip_cb_) return;
      cb = pending_skip_cb_;
      pending_skip_cb_ = nullptr;
      if (skip_failed_ || skip_remaining_ > 0) reported = 0;
      else reported = skip_report_total_;
      hlog("proxy_skip_complete reported=%lld failed=%d", (long long)reported,
           (skip_failed_ || skip_remaining_ > 0) ? 1 : 0);
      skip_remaining_ = 0;
      skip_report_total_ = 0;
      skip_failed_ = false;
    }
    if (cb) cb->Continue(reported);
  }
  void ScheduleDeliverRead() {
    bool post = false;
    {
      std::lock_guard<std::mutex> lock(lock_);
      if (pending_cb_ && !deliver_scheduled_) {
        deliver_scheduled_ = true;
        post = true;
      }
    }
    if (post) PostDeliverRead();
  }
  void DeliverReadOnIO() {
    CefRefPtr<CefResourceReadCallback> cb;
    void* out = nullptr;
    int cap = 0, n = 0;
    {
      std::lock_guard<std::mutex> lock(lock_);
      deliver_scheduled_ = false;
      if (!pending_cb_) return;
      bool has_data = offset_ < body_.size() ||
                      (synth_out_segments_active_ && synth_out_seg_index_ < synth_out_segs_.size());
      if (!has_data && !done_) return;
      cb = pending_cb_;
      pending_cb_ = nullptr;
      out = pending_out_;
      cap = pending_size_;
      pending_out_ = nullptr;
      pending_size_ = 0;
      if (has_data) {
        n = SynthCopyOutputLocked(out, cap);
      } else if (stream_failed_) {
        n = -2;
      } else {
        n = 0;
      }
    }
    if (cb) cb->Continue(n);
  }
  std::mutex lock_;
  CefRefPtr<CefRequest> request_;
  std::vector<DnrHeaderOp> ops_;
  CefRefPtr<CefRequestContext> context_;
  uint32_t view_id_ = 0;
  CefRefPtr<CefURLRequest> url_request_;
  CefRefPtr<CefCallback> open_cb_;
  CefRefPtr<CefResourceReadCallback> pending_cb_;
  CefRefPtr<CefResourceSkipCallback> pending_skip_cb_;
  void* pending_out_ = nullptr;
  int pending_size_ = 0;
  int64_t skip_remaining_ = 0, skip_report_total_ = 0;
  int64_t content_range_start_ = 0;
  std::vector<ProxyRangeSpec> request_multi_ranges_;
  bool synth_multipart_ = false, synth_done_ = false, synth_buffer_overflow_ = false;
  int synth_mode_ = 0;
  int64_t synth_total_ = 0, synth_in_pos_ = 0, synth_part_remaining_ = 0;
  size_t synth_part_index_ = 0;
  int synth_phase_ = 0;
  std::string synth_mime_;
  std::string synth_input_buffer_;
  bool synth_spooled_ = false;
  int synth_temp_fd_ = -1;
  int64_t synth_buffered_bytes_ = 0;
  std::vector<ProxySynthOutputSegment> synth_out_segs_;
  size_t synth_out_seg_index_ = 0;
  int64_t synth_out_seg_pos_ = 0;
  bool synth_out_segments_active_ = false;
  std::vector<ProxyRangeSpec> synth_parts_;
  bool done_ = false, failed_ = false, stream_failed_ = false;
  bool headers_started_ = false, deliver_scheduled_ = false;
  bool deliver_skip_scheduled_ = false, skip_failed_ = false;
  int status_ = 0;
  std::string status_text_, mime_, body_, redirect_url_;
  CefResponse::HeaderMap headers_;
  size_t offset_ = 0;
  IMPLEMENT_REFCOUNTING(DnrNetworkProxyResourceHandler);
};

class LambdaCefCallback : public CefCallback {
 public:
  LambdaCefCallback(std::function<void()> cont, std::function<void()> cancel)
      : cont_(std::move(cont)), cancel_(std::move(cancel)) {}
  void Continue() override {
    std::function<void()> f;
    { std::lock_guard<std::mutex> lock(lock_); f = std::move(cont_); cont_ = nullptr; }
    if (f) f();
  }
  void Cancel() override {
    std::function<void()> f;
    { std::lock_guard<std::mutex> lock(lock_); f = std::move(cancel_); cancel_ = nullptr; }
    if (f) f();
  }
 private:
  std::mutex lock_;
  std::function<void()> cont_, cancel_;
  IMPLEMENT_REFCOUNTING(LambdaCefCallback);
};

class WebRequestResponseHandler : public CefResourceHandler {
 public:
  WebRequestResponseHandler(CefRefPtr<CefResourceHandler> inner, uint32_t view_id,
                            std::string url, std::string method, std::string resource_type,
                            std::string initiator, uint32_t frame_id, std::string request_id)
      : inner_(std::move(inner)), view_id_(view_id), url_(std::move(url)), method_(std::move(method)),
        resource_type_(std::move(resource_type)), initiator_(std::move(initiator)),
        request_id_(std::move(request_id)), frame_id_(frame_id),
        state_(std::make_shared<WebRequestResponseState>()) {}

  bool Open(CefRefPtr<CefRequest> request, bool& handle_request, CefRefPtr<CefCallback> callback) override {
    handle_request = false;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      state_->open_callback = callback;
    }
    if (!inner_) { Failed(); return true; }
    CefRefPtr<WebRequestResponseHandler> self(this);
    CefRefPtr<CefCallback> inner_cb = new LambdaCefCallback(
        [self]() { self->InnerReady(); },
        [self]() { self->Failed(); });
    bool inner_handle = false;
    bool ok = inner_->Open(request, inner_handle, inner_cb);
    if (inner_handle) {
      if (ok) InnerReady();
      else Failed();
    } else if (!ok) {
      Failed();
    }
    return true;
  }

  void GetResponseHeaders(CefRefPtr<CefResponse> response, int64_t& length, CefString& redirect) override {
    bool decision_cancel = false, decision_redirect = false, decision_headers = false;
    std::string decision_redirect_url;
    CefResponse::HeaderMap decision_headers_map;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      decision_cancel = state_->cancel;
      decision_redirect = state_->redirect_set;
      decision_redirect_url = state_->redirect_url;
      decision_headers = state_->headers_set;
      decision_headers_map = state_->headers;
    }
    if (decision_cancel || failed_) {
      response->SetError(ERR_FAILED);
      response->SetStatus(500);
      response->SetStatusText("Failed");
      length = 0;
      {
        std::lock_guard<std::mutex> lock(data_mutex_);
        passthrough_ = false;
      }
      if (inner_) inner_->Cancel();
      return;
    }
    if (decision_redirect) {
      response->SetStatus(302);
      response->SetStatusText("Found");
      response->SetHeaderByName("Location", decision_redirect_url, true);
      redirect = decision_redirect_url;
      length = 0;
      {
        std::lock_guard<std::mutex> lock(data_mutex_);
        passthrough_ = false;
      }
      if (inner_) inner_->Cancel();
      return;
    }
    std::lock_guard<std::mutex> lock(data_mutex_);
    if (!inner_redirect_.empty()) {
      response->SetStatus(status_ >= 300 && status_ < 400 ? status_ : 302);
      response->SetStatusText(status_text_.empty() ? "Found" : status_text_);
      response->SetMimeType(mime_);
      CefResponse::HeaderMap out = decision_headers ? decision_headers_map : headers_;
      for (auto it = out.begin(); it != out.end();) {
        std::string k = dnr_lower(it->first.ToString());
        if (k == "content-length" || k == "transfer-encoding") it = out.erase(it);
        else ++it;
      }
      bool has_location = false;
      for (const auto& h : out)
        if (dnr_lower(h.first.ToString()) == "location") { has_location = true; break; }
      if (!has_location) out.insert({"Location", inner_redirect_});
      response->SetHeaderMap(out);
      redirect = inner_redirect_;
      length = 0;
      passthrough_ = false;
      return;
    }
    response->SetStatus(status_);
    response->SetStatusText(status_text_);
    response->SetMimeType(mime_);
    CefResponse::HeaderMap out = decision_headers ? decision_headers_map : headers_;
    for (auto it = out.begin(); it != out.end();) {
      if (dnr_lower(it->first.ToString()) == "content-length") it = out.erase(it);
      else ++it;
    }
    response->SetHeaderMap(out);
    length = inner_length_;
    passthrough_ = true;
  }

  bool Read(void* data_out, int bytes_to_read, int& bytes_read,
            CefRefPtr<CefResourceReadCallback> callback) override {
    bool pass = false;
    {
      std::lock_guard<std::mutex> lock(data_mutex_);
      pass = passthrough_ && !cancelled_;
    }
    if (!pass || !inner_) {
      bytes_read = 0;
      return false;
    }
    return inner_->Read(data_out, bytes_to_read, bytes_read, callback);
  }

  bool Skip(int64_t bytes_to_skip, int64_t& bytes_skipped,
            CefRefPtr<CefResourceSkipCallback> callback) override {
    bool blocked = false;
    {
      std::lock_guard<std::mutex> lock(data_mutex_);
      blocked = cancelled_ || !inner_redirect_.empty();
    }
    if (inner_ && !blocked) {
      bool state_blocked = false;
      if (state_) {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_blocked = state_->cancel || state_->redirect_set || state_->cancelled;
      }
      if (!state_blocked)
        return inner_->Skip(bytes_to_skip, bytes_skipped, callback);
    }
    bytes_skipped = -2;
    return false;
  }

  void Cancel() override {
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      state_->cancelled = true;
    }
    {
      std::lock_guard<std::mutex> lock(data_mutex_);
      cancelled_ = true;
      passthrough_ = false;
    }
    if (inner_) inner_->Cancel();
  }

 private:
  void Failed() {
    failed_ = true;
    CefPostTask(TID_IO, base::BindOnce(&webrequest_response_continue_io, state_));
  }

  void InnerReady() {
    if (inner_done_.exchange(true)) return;
    CefRefPtr<CefResponse> resp = CefResponse::Create();
    int64_t inner_length = -1;
    CefString inner_redirect;
    inner_->GetResponseHeaders(resp, inner_length, inner_redirect);
    int status = resp->GetStatus();
    std::string status_text = resp->GetStatusText().ToString();
    std::string mime = resp->GetMimeType().ToString();
    CefResponse::HeaderMap headers;
    resp->GetHeaderMap(headers);
    bool has_ct = false;
    for (const auto& h : headers)
      if (dnr_lower(h.first.ToString()) == "content-type") { has_ct = true; break; }
    if (!has_ct && !mime.empty()) headers.insert({"Content-Type", mime});
    {
      std::lock_guard<std::mutex> lock(data_mutex_);
      status_ = status;
      status_text_ = status_text;
      mime_ = mime;
      headers_ = headers;
      inner_length_ = inner_length;
      inner_redirect_ = inner_redirect.ToString();
    }
    std::string base = webrequest_base_details(view_id_, frame_id_, request_id_, url_, method_,
                                               resource_type_, initiator_);
    std::string status_line = "HTTP/1.1 " + std::to_string(status) +
                              (status_text.empty() ? "" : " " + status_text);
    std::string details = base.substr(0, base.size() - 1) +
        ",\"statusCode\":" + std::to_string(status) +
        ",\"statusLine\":" + json_quote(status_line) +
        ",\"responseHeaders\":" + webrequest_headers_json(headers) + "}";
    CefPostTask(TID_UI, base::BindOnce(&extension_webrequest_response_dispatch_ui, state_,
                                       view_id_, details, url_));
  }

  CefRefPtr<CefResourceHandler> inner_;
  uint32_t view_id_ = 0;
  std::string url_, method_, resource_type_, initiator_, request_id_;
  uint32_t frame_id_ = 0;
  std::shared_ptr<WebRequestResponseState> state_;
  std::atomic<bool> inner_done_{false};
  bool failed_ = false;
  std::mutex data_mutex_;
  int status_ = 0;
  int64_t inner_length_ = -1;
  std::string status_text_, mime_, inner_redirect_;
  CefResponse::HeaderMap headers_;
  bool passthrough_ = false, cancelled_ = false;
  IMPLEMENT_REFCOUNTING(WebRequestResponseHandler);
};

class DnrResourceRequestHandler : public CefResourceRequestHandler {
 public:
  DnrResourceRequestHandler(uint32_t view, std::vector<DnrRule> rules, std::string initiator,
                            bool webrequest_blocking = false)
      : view_(view), rules_(std::move(rules)), initiator_(std::move(initiator)),
        webrequest_blocking_(webrequest_blocking) {}
  ReturnValue OnBeforeResourceLoad(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                                   CefRefPtr<CefRequest> request,
                                   CefRefPtr<CefCallback> callback) override {
    if (!request) return RV_CONTINUE;
    std::string url = request->GetURL().ToString();
    std::string method = request->GetMethod().ToString();
    std::string resource_type = dnr_resource_type_name(request->GetResourceType());
    std::lock_guard<std::recursive_mutex> state(state_lock);
    auto vit = views.find(view_);
    View* v = vit != views.end() ? vit->second : nullptr;
    uint32_t frame_id = extension_frame_id_for(v, frame);
    if (!wr_started_) {
      wr_started_ = true;
      wr_id_ = std::to_string(next_webrequest_id.fetch_add(1));
      wr_url_ = url;
      wr_method_ = method;
      wr_type_ = resource_type;
      wr_frame_id_ = frame_id;
      wr_initiator_ = initiator_;
    }
    std::string frame_url = (resource_type == "main_frame") ? url : (frame ? frame->GetURL().ToString() : "");
    int allow_priority = dnr_get_allow_priority(view_, frame_url);
    for (const auto& rule : rules_) {
      if (!dnr_rule_matches(rule, url, method, resource_type, initiator_)) continue;
      if (rule.action == "allow") break;
      if (rule.action == "allowAllRequests") {
        if (resource_type == "main_frame" || resource_type == "sub_frame") {
          std::string record_url = resource_type == "main_frame" ? url : (frame_url.empty() ? url : frame_url);
          dnr_record_allow_all(view_, record_url, rule.priority);
          dnr_record_allow_all(view_, url, rule.priority);
          if (rule.priority > allow_priority) allow_priority = rule.priority;
          break;
        }
        continue;
      }
      if (allow_priority >= 0 && rule.priority <= allow_priority) continue;
      if (rule.action == "block") {
        hlog("dnr_block view=%u url=%s rule=%d", view_, url.c_str(), rule.id);
        std::string base = webrequest_base_details(view_, wr_frame_id_, wr_id_, url, method, resource_type, initiator_);
        extension_webrequest_dispatch(view_, "onErrorOccurred",
            base.substr(0, base.size() - 1) + ",\"error\":\"net::ERR_BLOCKED_BY_CLIENT\"}");
        return RV_CANCEL;
      }
      if (rule.action == "redirect") {
        std::string new_url = dnr_redirect_url(rule, url);
        if (!new_url.empty()) {
          hlog("dnr_redirect view=%u url=%s -> %s rule=%d", view_, url.c_str(), new_url.c_str(), rule.id);
          std::string base = webrequest_base_details(view_, wr_frame_id_, wr_id_, url, method, resource_type, initiator_);
          extension_webrequest_dispatch(view_, "onBeforeRedirect",
              base.substr(0, base.size() - 1) + ",\"redirectUrl\":" + json_quote(new_url) + "}");
          request->SetURL(new_url);
          url = new_url;
        }
        break;
      }
      if (rule.action == "upgradeScheme") {
        if (url.rfind("http://", 0) == 0) {
          std::string new_url = "https://" + url.substr(7);
          request->SetURL(new_url);
        }
        break;
      }
      if (rule.action == "modifyHeaders") {
        for (const auto& h : rule.request_headers) {
          if (h.operation == "set")
            request->SetHeaderByName(h.name, h.value, true);
          else if (h.operation == "append")
            request->SetHeaderByName(h.name, h.value, false);
          else if (h.operation == "remove")
            request->SetHeaderByName(h.name, "", true);
        }
      }
    }
    url = request->GetURL().ToString();
    wr_url_ = url;
    std::string base = webrequest_base_details(view_, frame_id, wr_id_, url, method, resource_type, initiator_);
    if (webrequest_blocking_) {
      CefRequest::HeaderMap headers;
      request->GetHeaderMap(headers);
      std::string with_headers = base.substr(0, base.size() - 1) +
          ",\"requestHeaders\":" + webrequest_headers_json(headers) + "}";
      auto pending = std::make_shared<PendingWebRequestBlock>();
      pending->view_id = view_;
      pending->callback = callback;
      pending->request = request;
      pending->block_id = std::to_string(next_webrequest_block_id.fetch_add(1));
      pending->event_name = "onBeforeRequest";
      pending->details_json = base;
      pending->url = url;
      pending->request_id = wr_id_;
      pending->method = method;
      pending->type = resource_type;
      pending->initiator = initiator_;
      pending->frame_id = frame_id;
      pending->stage = 0;
      pending->remaining = 0;
      pending->next = delegate(request);
      pending->browser = browser;
      pending->frame = frame;
      {
        std::lock_guard<std::mutex> lock(webrequest_block_lock);
        webrequest_blocks[pending->block_id] = pending;
      }
      CefPostTask(TID_UI, base::BindOnce(&extension_webrequest_block_dispatch_ui, pending));
      return RV_CONTINUE_ASYNC;
    }
    extension_webrequest_dispatch(view_, "onBeforeRequest", base);
    CefRequest::HeaderMap headers;
    request->GetHeaderMap(headers);
    std::string with_headers = base.substr(0, base.size() - 1) +
        ",\"requestHeaders\":" + webrequest_headers_json(headers) + "}";
    extension_webrequest_dispatch(view_, "onBeforeSendHeaders", with_headers);
    extension_webrequest_dispatch(view_, "onSendHeaders", with_headers);
    CefRefPtr<CefResourceRequestHandler> del = delegate(request);
    if (del) return del->OnBeforeResourceLoad(browser, frame, request, callback);
    return RV_CONTINUE;
  }
  CefRefPtr<CefResourceHandler> GetResourceHandler(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                                                   CefRefPtr<CefRequest> request) override {
    if (!request) return nullptr;
    std::string url = request->GetURL().ToString();
    std::string method = request->GetMethod().ToString();
    std::string rtype = dnr_resource_type_name(request->GetResourceType());
    std::string frame_url = (rtype == "main_frame") ? url : (frame ? frame->GetURL().ToString() : "");
    int allow_priority = dnr_get_allow_priority(view_, frame_url);
    std::vector<DnrHeaderOp> ops = dnr_response_header_ops(rules_, url, method, rtype,
                                                           initiator_, allow_priority);
    CefRefPtr<CefResourceRequestHandler> del = delegate(request);
    CefRefPtr<CefResourceHandler> inner = del ? del->GetResourceHandler(browser, frame, request) : nullptr;
    std::string scheme = url.substr(0, url.find(':'));
    if (!ops.empty()) {
      if (inner) inner = new HeaderModifyResourceHandler(inner, std::move(ops));
      else if (scheme == "http" || scheme == "https") {
        CefRefPtr<CefRequestContext> ctx = browser ? browser->GetHost()->GetRequestContext() : nullptr;
        inner = new DnrNetworkProxyResourceHandler(request, std::move(ops), ctx, view_);
      }
    }
    if (webrequest_blocking_ && (inner || scheme == "http" || scheme == "https")) {
      if (!inner) {
        CefRefPtr<CefRequestContext> ctx = browser ? browser->GetHost()->GetRequestContext() : nullptr;
        inner = new DnrNetworkProxyResourceHandler(request, std::vector<DnrHeaderOp>(), ctx, view_);
      }
      if (inner) {
        wr_headers_blocking_handled_ = true;
        if (wr_id_.empty()) wr_id_ = std::to_string(next_webrequest_id.fetch_add(1));
        return new WebRequestResponseHandler(inner, view_, url, method, rtype, initiator_,
                                             wr_frame_id_, wr_id_);
      }
    }
    return inner;
  }
  void OnResourceLoadComplete(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                              CefRefPtr<CefRequest> request, CefRefPtr<CefResponse> response,
                              URLRequestStatus status, int64_t received_content_length) override {
    if (request) {
      std::string url = request->GetURL().ToString();
      std::string method = request->GetMethod().ToString();
      std::string rtype = wr_type_.empty() ? dnr_resource_type_name(request->GetResourceType()) : wr_type_;
      if (!wr_started_) {
        wr_started_ = true;
        wr_id_ = std::to_string(next_webrequest_id.fetch_add(1));
        std::lock_guard<std::recursive_mutex> state(state_lock);
        auto vit = views.find(view_);
        wr_frame_id_ = extension_frame_id_for(vit != views.end() ? vit->second : nullptr, frame);
      }
      std::string base = webrequest_base_details(view_, wr_frame_id_, wr_id_, url, method, rtype, initiator_);
      if (status == UR_FAILED || status == UR_CANCELED) {
        std::string err = status == UR_CANCELED ? "net::ERR_ABORTED" : "net::ERR_FAILED";
        extension_webrequest_dispatch(view_, "onErrorOccurred",
            base.substr(0, base.size() - 1) + ",\"error\":" + json_quote(err) + "}");
      } else {
        int status_code = response ? response->GetStatus() : 0;
        std::string status_line = response ? response->GetStatusText().ToString() : "";
        CefResponse::HeaderMap rh;
        if (response) response->GetHeaderMap(rh);
        std::string resp_json = ",\"statusCode\":" + std::to_string(status_code) +
                                ",\"statusLine\":" + json_quote(status_line) +
                                ",\"responseHeaders\":" + webrequest_headers_json(rh);
        std::string details = base.substr(0, base.size() - 1) + resp_json + "}";
        if (!wr_headers_blocking_handled_)
          extension_webrequest_dispatch(view_, "onHeadersReceived", details);
        extension_webrequest_dispatch(view_, "onResponseStarted", details);
        extension_webrequest_dispatch(view_, "onCompleted",
            details.substr(0, details.size() - 1) + ",\"fromCache\":false}");
      }
    }
    CefRefPtr<CefResourceRequestHandler> del = delegate(request);
    if (del) del->OnResourceLoadComplete(browser, frame, request, response, status, received_content_length);
  }
  void OnResourceRedirect(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                          CefRefPtr<CefRequest> request, CefRefPtr<CefResponse> response,
                          CefString& new_url) override {
    CefRefPtr<CefResourceRequestHandler> del = delegate(request);
    if (del) del->OnResourceRedirect(browser, frame, request, response, new_url);
  }
  bool OnResourceResponse(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                          CefRefPtr<CefRequest> request, CefRefPtr<CefResponse> response) override {
    CefRefPtr<CefResourceRequestHandler> del = delegate(request);
    return del ? del->OnResourceResponse(browser, frame, request, response) : false;
  }
  CefRefPtr<CefResponseFilter> GetResourceResponseFilter(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                                                         CefRefPtr<CefRequest> request,
                                                         CefRefPtr<CefResponse> response) override {
    CefRefPtr<CefResourceRequestHandler> del = delegate(request);
    return del ? del->GetResourceResponseFilter(browser, frame, request, response) : nullptr;
  }
 private:
  // one handler for the request's address: it keeps the application's answer between its calls
  CefRefPtr<CefResourceRequestHandler> delegate(CefRefPtr<CefRequest> request) {
    std::string url = request ? request->GetURL().ToString() : "";
    if (!del_created_ || url != del_url_) {
      del_ = create_view_resource_request_handler(view_, url,
                                                  request ? web_resource_context_for_type(request->GetResourceType()) : 0);
      del_url_ = url;
      del_created_ = true;
    }
    return del_;
  }
  CefRefPtr<CefResourceRequestHandler> del_;
  std::string del_url_;
  bool del_created_ = false;
  uint32_t view_;
  std::vector<DnrRule> rules_;
  std::string initiator_;
  bool webrequest_blocking_ = false;
  bool wr_headers_blocking_handled_ = false;
  bool wr_started_ = false;
  std::string wr_id_, wr_url_, wr_method_, wr_type_, wr_initiator_;
  uint32_t wr_frame_id_ = 0;
  IMPLEMENT_REFCOUNTING(DnrResourceRequestHandler);
};

class BodyResourceHandler : public CefResourceHandler {
 public:
  BodyResourceHandler(int status, std::string status_text, std::string mime, std::string body)
      : status_(status), status_text_(std::move(status_text)), mime_(std::move(mime)),
        body_(std::move(body)) {}
  bool Open(CefRefPtr<CefRequest>, bool& handle_request, CefRefPtr<CefCallback>) override {
    handle_request = true;
    return true;
  }
  void GetResponseHeaders(CefRefPtr<CefResponse> response, int64_t& length, CefString&) override {
    response->SetStatus(status_);
    response->SetStatusText(status_text_);
    response->SetMimeType(mime_);
    CefResponse::HeaderMap headers;
    headers.insert({"Access-Control-Allow-Origin", "*"});
    headers.insert({"Cache-Control", "no-store"});
    response->SetHeaderMap(headers);
    length = static_cast<int64_t>(body_.size());
  }
  bool Read(void* out, int size, int& read, CefRefPtr<CefResourceReadCallback>) override {
    size_t avail = body_.size() > offset_ ? body_.size() - offset_ : 0;
    read = static_cast<int>(std::min<size_t>(static_cast<size_t>(size), avail));
    if (read <= 0) { read = 0; return false; }
    memcpy(out, body_.data() + offset_, read);
    offset_ += read;
    return true;
  }
  void Cancel() override {}
 private:
  int status_;
  std::string status_text_, mime_, body_;
  size_t offset_ = 0;
  IMPLEMENT_REFCOUNTING(BodyResourceHandler);
};

static bool extension_read_file(const std::string& path, std::string* out) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  std::string data;
  char buf[65536];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) data.append(buf, n);
  fclose(f);
  *out = std::move(data);
  return true;
}

static std::string extension_manifest_default_page(const std::string& manifest_json) {
  if (!manifest_json.empty()) {
    CefRefPtr<CefValue> parsed = CefParseJSON(manifest_json, JSON_PARSER_RFC);
    if (parsed && parsed->GetType() == VTYPE_DICTIONARY) {
      CefRefPtr<CefDictionaryValue> manifest = parsed->GetDictionary();
      if (manifest) {
        CefRefPtr<CefDictionaryValue> action = manifest->GetDictionary("action");
        if (action) {
          std::string popup = action->GetString("default_popup").ToString();
          if (!popup.empty()) return popup;
        }
        CefRefPtr<CefDictionaryValue> browser_action = manifest->GetDictionary("browser_action");
        if (browser_action) {
          std::string popup = browser_action->GetString("default_popup").ToString();
          if (!popup.empty()) return popup;
        }
        CefRefPtr<CefDictionaryValue> options_ui = manifest->GetDictionary("options_ui");
        if (options_ui) {
          std::string page = options_ui->GetString("page").ToString();
          if (!page.empty()) return page;
        }
        std::string page = manifest->GetString("options_page").ToString();
        if (!page.empty()) return page;
      }
    }
  }
  return "index.html";
}

static std::string extension_options_page_for_manifest(const std::string& manifest_json) {
  if (manifest_json.empty()) return "";
  CefRefPtr<CefValue> parsed = CefParseJSON(manifest_json, JSON_PARSER_RFC);
  if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) return "";
  CefRefPtr<CefDictionaryValue> manifest = parsed->GetDictionary();
  if (!manifest) return "";
  CefRefPtr<CefDictionaryValue> options_ui = manifest->GetDictionary("options_ui");
  if (options_ui) {
    std::string page = options_ui->GetString("page").ToString();
    if (!page.empty()) return page;
  }
  return manifest->GetString("options_page").ToString();
}

static CefRefPtr<CefResourceHandler> create_extension_resource_handler(const std::string& url) {
  static const char prefix[] = "chrome-extension://";
  static const char internal_prefix[] = "wv2-extension://";
  size_t start = 0;
  if (url.rfind(prefix, 0) == 0) start = sizeof(prefix) - 1;
  else if (url.rfind(internal_prefix, 0) == 0) start = sizeof(internal_prefix) - 1;
  else return nullptr;
  size_t slash = url.find('/', start);
  std::string host = url.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
  size_t colon = host.find(':');
  if (colon != std::string::npos) host.resize(colon);
  std::string path = slash == std::string::npos ? "/" : url.substr(slash);
  size_t mark = path.find_first_of("?#");
  if (mark != std::string::npos) path.resize(mark);
  path = url_decode_path(path);
  ExtensionRootInfo root;
  {
    std::lock_guard<std::mutex> lock(extension_roots_lock);
    auto it = extension_roots.find(host);
    if (it == extension_roots.end()) {
      static const std::string nf = "Extension Not Found";
      return new BodyResourceHandler(404, "Not Found", "text/plain", nf);
    }
    root = it->second;
  }
  if (path.empty() || path.back() == '/') path += extension_manifest_default_page(root.manifest_json);
  std::vector<std::string> parts;
  size_t pos = 0;
  bool bad = path.find("..") != std::string::npos;
  while (!bad && pos <= path.size()) {
    size_t next = path.find('/', pos);
    if (next == std::string::npos) next = path.size();
    std::string part = path.substr(pos, next - pos);
    if (!part.empty() && part != ".") parts.push_back(part);
    if (next == path.size()) break;
    pos = next + 1;
  }
  if (bad || parts.empty()) {
    static const std::string nf = "Not Found";
    return new BodyResourceHandler(404, "Not Found", "text/plain", nf);
  }
  std::string full = root.folder;
  for (const auto& part : parts) full += "/" + part;
  std::string body;
  if (!extension_read_file(full, &body)) {
    static const std::string nf = "Not Found";
    return new BodyResourceHandler(404, "Not Found", "text/plain", nf);
  }
  std::string ext;
  size_t dot = full.rfind('.');
  if (dot != std::string::npos) ext = full.substr(dot + 1);
  std::string mime = CefGetMimeType(ext).ToString();
  if (mime.empty()) mime = "application/octet-stream";
  if (mime == "text/html" || ext == "html" || ext == "htm") {
    std::string base = "chrome-extension://" + host + "/";
    std::string granted_state = "{}";
    {
      std::lock_guard<std::mutex> lock(extension_grant_cache_lock);
      auto git = extension_grant_cache.find(host);
      if (git != extension_grant_cache.end()) granted_state = git->second;
    }
    std::string js =
      "(function(){try{if(!window.__wv2_ext_init)return;"
      "var c=window.__wv2_ext_init(" + json_quote(host) + "," + json_quote(base) + "," +
      json_quote(root.manifest_json) + "," + json_quote(granted_state) + ");"
      "window.chrome=window.chrome||{};"
      "['storage','scripting','declarativeNetRequest','webRequest','alarms','notifications','contextMenus'].forEach(function(k){"
      "try{Object.defineProperty(window.chrome,k,{configurable:true,enumerable:true,get:function(){return c[k];}});}catch(e){}"
      "});"
      "window.chrome.runtime=c.runtime;"
      "window.chrome.tabs=c.tabs;window.chrome.windows=c.windows;"
      "window.chrome.permissions=c.permissions;"
      "if(c.action) window.chrome.action=c.action;"
      "window.chrome.i18n=c.i18n;"
      "}catch(e){try{console.error('WV2 extension page init',e);}catch(_){}}})();";
    std::string script = "<script>" + extension_script_safe(js) + "</script>";
    size_t head = extension_find_ci(body, "<head");
    size_t at = 0;
    if (head != std::string::npos) {
      size_t gt = body.find('>', head);
      if (gt != std::string::npos) at = gt + 1;
    }
    body.insert(at, script);
    mime = "text/html";
  }
  return new BodyResourceHandler(200, "OK", mime, std::move(body));
}

class ExtensionSchemeHandlerFactory : public CefSchemeHandlerFactory {
 public:
  CefRefPtr<CefResourceHandler> Create(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                       const CefString&, CefRefPtr<CefRequest> request) override {
    return create_extension_resource_handler(request ? request->GetURL().ToString() : "");
  }
  IMPLEMENT_REFCOUNTING(ExtensionSchemeHandlerFactory);
};

// ---------------------------------------------------------------------------
// Browser callbacks

static uint32_t windows_modifiers(uint32_t cef) {
  uint32_t m = 0;
  if (cef & EVENTFLAG_SHIFT_DOWN) m |= WV2_MOD_SHIFT;
  if (cef & EVENTFLAG_CONTROL_DOWN) m |= WV2_MOD_CONTROL;
  if (cef & EVENTFLAG_ALT_DOWN) m |= WV2_MOD_ALT;
  return m;
}

// Keys WebView2 reports as accelerators: with Ctrl or Alt, keys that don't type
// a character, and Escape; modifier keys alone never are.
static bool is_accelerator(const CefKeyEvent& e) {
  int vk = e.windows_key_code;
  if (vk == 0x10 || vk == 0x11 || vk == 0x12 || vk == 0x5b || vk == 0x5c) return false;  // Shift Ctrl Alt Win
  if (vk == 0x1b) return true;
  if (e.modifiers & (EVENTFLAG_CONTROL_DOWN | EVENTFLAG_ALT_DOWN)) return true;
  if (vk >= 0x70 && vk <= 0x87) return true;  // F1-F24
  return e.character == 0 || e.character < 0x20;
}

// Maps CEF permission request bits to a WebView2 permission kind.
static int wv2_permission_kind(uint32_t bits) {
  if (bits & CEF_PERMISSION_TYPE_GEOLOCATION) return 3;
  if (bits & CEF_PERMISSION_TYPE_CLIPBOARD) return 6;
  if (bits & CEF_PERMISSION_TYPE_LOCAL_FONTS) return 10;
  if (bits & CEF_PERMISSION_TYPE_NOTIFICATIONS) return 4;
  if (bits & CEF_PERMISSION_TYPE_MIDI_SYSEX) return 11;
  if (bits & CEF_PERMISSION_TYPE_WINDOW_MANAGEMENT) return 12;
  if (bits & CEF_PERMISSION_TYPE_SENSORS) return 5;
  if (bits & (CEF_PERMISSION_TYPE_CAMERA_STREAM | CEF_PERMISSION_TYPE_CAMERA_PAN_TILT_ZOOM)) return 2;
  if (bits & CEF_PERMISSION_TYPE_MIC_STREAM) return 1;
  if (bits & CEF_PERMISSION_TYPE_MULTIPLE_DOWNLOADS) return 7;
  if (bits & CEF_PERMISSION_TYPE_FILE_SYSTEM_ACCESS) return 8;
  return 0;
}

static std::string permission_normalize_origin(std::string origin) {
  while (!origin.empty() && (origin.back() == '/' || origin.back() == ' ')) origin.pop_back();
  for (char& c : origin) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  return origin;
}

static uint32_t permission_frame_id_for_cef_frame(View* v, CefRefPtr<CefFrame> frame) {
  if (!v || !frame || frame->IsMain()) return 0;
  std::string identifier = frame->GetIdentifier().ToString();
  if (!identifier.empty()) {
    auto it = v->frame_ids.find(identifier);
    if (it != v->frame_ids.end()) return it->second;
    for (const auto& kv : v->frame_identifiers)
      if (kv.second == identifier) return kv.first;
  }
  for (const auto& kv : v->frame_refs) {
    if (!kv.second) continue;
    if (kv.second.get() == frame.get() ||
        (!identifier.empty() && kv.second->GetIdentifier().ToString() == identifier))
      return kv.first;
  }
  return 0;
}

// CEF's generic permission prompt callback has no frame parameter. Attribute the
// prompt to the exact non-main frame from renderer API intent instrumentation,
// falling back to origin/focused-frame disambiguation and finally the main frame.
static uint32_t permission_frame_for_origin(View* v, CefRefPtr<CefBrowser> browser,
                                            const std::string& requesting_origin) {
  if (!v) return 0;
  std::string want = permission_normalize_origin(requesting_origin);
  uint32_t match = 0;
  int count = 0;
  CefRefPtr<CefFrame> match_frame;
  std::set<CefFrame*> seen;
  for (const auto& kv : v->frame_refs) {
    CefRefPtr<CefFrame> frame = kv.second;
    if (!frame || frame->IsMain() || !seen.insert(frame.get()).second) continue;
    if (permission_normalize_origin(frame->GetURL().ToString()) == want) {
      count++;
      if (!match) { match = kv.first; match_frame = frame; }
    }
  }
  if (count == 1) return match;
  if (count > 1) {
    CefRefPtr<CefFrame> focused = browser ? browser->GetFocusedFrame() : nullptr;
    if (focused && !focused->IsMain() &&
        permission_normalize_origin(focused->GetURL().ToString()) == want) {
      for (const auto& kv : v->frame_refs)
        if (kv.second && kv.second.get() == focused.get()) return kv.first;
    }
  }
  return 0;
}

static void record_permission_intent(View* v, int kind, uint32_t frame_id) {
  if (!v || kind <= 0) return;
  uint64_t now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
  auto& q = v->permission_intents[kind];
  q.push_back({frame_id, now});
  while (q.size() > 8) q.pop_front();
}

static std::string permission_intent_wrapper_js() {
  return R"JS((function(){
  if (window.__wv2_perm_wrapped) return;
  window.__wv2_perm_wrapped = true;
  const notify = window.__wv2_nativePermNotify;
  if (typeof notify !== 'function') return;
  // ICoreWebView2Frame::NameChanged follows window.name
  try {
    const nameChanged = window.__wv2_nativeNameChanged;
    const d = Object.getOwnPropertyDescriptor(window, 'name');
    if (typeof nameChanged === 'function' && d && d.set && d.configurable) {
      Object.defineProperty(window, 'name', {
        get: d.get,
        set: function(value) {
          const before = d.get.call(this);
          d.set.call(this, value);
          const after = d.get.call(this);
          if (after !== before) { try { nameChanged(after); } catch (e) {} }
        },
        configurable: true, enumerable: d.enumerable
      });
    }
  } catch (e) {}
  const install = function(obj, name, kind) {
    if (!obj) return;
    try {
      const orig = obj[name];
      if (typeof orig !== 'function') return;
      const wrapped = function() {
        try { notify(kind); } catch (e) {}
        return orig.apply(this, arguments);
      };
      try { obj[name] = wrapped; } catch (e) {}
      if (obj[name] !== wrapped) {
        try { Object.defineProperty(obj, name, {value: wrapped, configurable: true, writable: true}); } catch (e) {}
      }
    } catch (e) {}
  };
  const installCtor = function(name, kind) {
    try {
      const Orig = window[name];
      if (typeof Orig !== 'function') return;
      const Wrapped = function() {
        try { notify(kind); } catch (e) {}
        return new (Function.prototype.bind.apply(Orig, [null].concat(Array.prototype.slice.call(arguments))))();
      };
      Wrapped.prototype = Orig.prototype;
      try { window[name] = Wrapped; } catch (e) {}
      if (window[name] !== Wrapped) {
        try { Object.defineProperty(window, name, {value: Wrapped, configurable: true, writable: true}); } catch (e) {}
      }
    } catch (e) {}
  };
  try { install(navigator.geolocation, 'getCurrentPosition', 3); install(navigator.geolocation, 'watchPosition', 3); } catch (e) {}
  try { if (window.Notification) install(window.Notification, 'requestPermission', 4); } catch (e) {}
  try { if (navigator.clipboard) { install(navigator.clipboard, 'readText', 6); install(navigator.clipboard, 'read', 6); } } catch (e) {}
  try { install(navigator, 'requestMIDIAccess', 11); } catch (e) {}
  try { install(window, 'showOpenFilePicker', 8); install(window, 'showSaveFilePicker', 8); install(window, 'showDirectoryPicker', 8); } catch (e) {}
  try { if (window.getScreenDetails) install(window, 'getScreenDetails', 12); } catch (e) {}
  try { installCtor('Accelerometer', 5); installCtor('Gyroscope', 5); installCtor('Magnetometer', 5);
        installCtor('AmbientLightSensor', 5); installCtor('GravitySensor', 5);
        installCtor('LinearAccelerationSensor', 5); installCtor('AbsoluteOrientationSensor', 5);
        installCtor('RelativeOrientationSensor', 5); } catch (e) {}
  try { if (window.HTMLMediaElement) install(window.HTMLMediaElement.prototype, 'play', 9); } catch (e) {}
  const gestureNotify = window.__wv2_nativeUserGesture;
  try { delete window.__wv2_nativeUserGesture; } catch (e) {}
  if (typeof gestureNotify === 'function') {
    // strict: a page's getter could get hold of these by its .caller otherwise. And the type is not
    // asked for, as a page can change what that says; isTrusted it cannot
    const markGesture = function(ev) {
      'use strict';
      if (ev && ev.isTrusted) { try { gestureNotify(false); } catch (e) {} }
    };
    const markTouch = function(ev) {
      'use strict';
      if (ev && ev.isTrusted) { try { gestureNotify(true); } catch (e) {} }
    };
    try { window.addEventListener('touchstart', markTouch, {capture: true, passive: true}); } catch (e) {}
    ['pointerdown', 'mousedown', 'keydown', 'click'].forEach(function(type) {
      try { window.addEventListener(type, markGesture, true); } catch (e) {}
    });
  }
})();)JS";
}

static void cert_append_u32(std::string& out, uint32_t value) {
  out.append(reinterpret_cast<const char*>(&value), 4);
}
static void cert_append_double(std::string& out, double value) {
  out.append(reinterpret_cast<const char*>(&value), 8);
}
static void cert_append_lp(std::string& out, const std::string& value) {
  cert_append_u32(out, static_cast<uint32_t>(value.size()));
  out += value;
}
static std::string cert_binary_string(CefRefPtr<CefBinaryValue> binary) {
  if (!binary) return "";
  size_t size = binary->GetSize();
  std::string out(size, '\0');
  if (size) binary->GetData(&out[0], size, 0);
  while (!out.empty() && out.back() == '\0') out.pop_back();
  return out;
}
static std::string cert_serial_hex(CefRefPtr<CefX509Certificate> cert) {
  if (!cert) return "";
  std::string bytes = cert_binary_string(cert->GetSerialNumber());
  static const char hex[] = "0123456789abcdef";
  std::string out;
  for (unsigned char c : bytes) { out += hex[c >> 4]; out += hex[c & 15]; }
  return out;
}
static void principal_add_part(std::string& out, const char* key, const std::string& value) {
  if (value.empty()) return;
  if (!out.empty()) out += ", ";
  out += key;
  out += "=";
  out += value;
}
static std::string cert_principal_text(CefRefPtr<CefX509CertPrincipal> principal) {
  if (!principal) return "";
  std::string out;
  principal_add_part(out, "CN", principal->GetCommonName().ToString());
  std::vector<CefString> orgs;
  principal->GetOrganizationNames(orgs);
  for (const auto& org : orgs) principal_add_part(out, "O", org.ToString());
  std::vector<CefString> ous;
  principal->GetOrganizationUnitNames(ous);
  for (const auto& ou : ous) principal_add_part(out, "OU", ou.ToString());
  principal_add_part(out, "L", principal->GetLocalityName().ToString());
  principal_add_part(out, "ST", principal->GetStateOrProvinceName().ToString());
  principal_add_part(out, "C", principal->GetCountryName().ToString());
  return out;
}
static double cert_valid_time(CefBaseTime time) {
  if (time.val <= 0) return 0.0;
  return static_cast<double>(time.val) / 1000000.0 - 11644473600.0;
}
static std::string cert_chain_blob(CefRefPtr<CefX509Certificate> cert) {
  std::string out;
  CefX509Certificate::IssuerChainBinaryList chain;
  if (cert) cert->GetPEMEncodedIssuerChain(chain);
  cert_append_u32(out, static_cast<uint32_t>(chain.size()));
  for (const auto& item : chain) cert_append_lp(out, cert_binary_string(item));
  return out;
}
struct CertMetadata {
  std::string subject, issuer, serial, display_name, pem, chain;
  double valid_from = 0.0, valid_to = 0.0;
};
static CertMetadata cert_metadata(CefRefPtr<CefX509Certificate> cert) {
  CertMetadata info;
  if (!cert) { info.chain = cert_chain_blob(nullptr); return info; }
  info.subject = cert_principal_text(cert->GetSubject());
  info.issuer = cert_principal_text(cert->GetIssuer());
  if (cert->GetSubject()) info.display_name = cert->GetSubject()->GetDisplayName().ToString();
  if (info.display_name.empty()) info.display_name = info.subject;
  info.serial = cert_serial_hex(cert);
  info.pem = cert_binary_string(cert->GetPEMEncoded());
  info.valid_from = cert_valid_time(cert->GetValidStart());
  info.valid_to = cert_valid_time(cert->GetValidExpiry());
  info.chain = cert_chain_blob(cert);
  return info;
}
static void append_server_cert_fields(std::vector<std::string>& fields, CefRefPtr<CefX509Certificate> cert) {
  CertMetadata info = cert_metadata(cert);
  fields.push_back(info.subject);
  fields.push_back(info.issuer);
  fields.push_back(info.serial);
  fields.push_back(info.display_name);
  fields.push_back(info.pem);
  fields.push_back(std::to_string(info.valid_from));
  fields.push_back(std::to_string(info.valid_to));
  fields.push_back(info.chain);
}
static std::string build_client_cert_blob(const CefRequestHandler::X509CertificateList& certs) {
  std::string out;
  cert_append_u32(out, static_cast<uint32_t>(certs.size()));
  for (const auto& cert : certs) {
    CertMetadata info = cert_metadata(cert);
    cert_append_lp(out, info.subject);
    cert_append_lp(out, info.issuer);
    cert_append_lp(out, info.serial);
    cert_append_lp(out, info.display_name);
    cert_append_lp(out, info.pem);
    cert_append_u32(out, 2);  // COREWEBVIEW2_CLIENT_CERTIFICATE_KIND_OTHER
    cert_append_double(out, info.valid_from);
    cert_append_double(out, info.valid_to);
    out += info.chain;
  }
  return out;
}

// the user agent: Edge's on Windows unless the application sets one, with the platform and
// client hints a Windows Edge reports either way
static void apply_user_agent(struct View* v, const std::string& ua);

static void open_default_popup(uint32_t opener, std::string url, int width, int height);

static bool is_custom_scheme(const std::string& scheme);

// An address the browser has no page for: another application may
static bool is_external_url(const std::string& url) {
  std::string scheme = url.substr(0, url.find(':'));
  std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  static const std::set<std::string> internal_schemes = {
      "http", "https", "file", "filesystem", "data", "about", "blob", "chrome-extension", "ws", "wss",
      "wv2-extension", "chrome", "chrome-error", "chrome-untrusted", "devtools", "view-source", "javascript"};
  return !scheme.empty() && !internal_schemes.count(scheme) && !is_custom_scheme(scheme);
}

// The origin of an address, as WebView2 writes one; empty for pages without
static std::string origin_of(const std::string& url) {
  CefURLParts parts;
  if (!CefParseURL(url, parts)) return "";
  std::string scheme = CefString(&parts.scheme).ToString(), host = CefString(&parts.host).ToString(),
              port = CefString(&parts.port).ToString();
  if (scheme == "file") return "file:///";
  if ((scheme != "http" && scheme != "https") || host.empty()) return "";
  return scheme + "://" + host + (port.empty() ? "" : ":" + port) + "/";
}

// The application decides whether the link may be opened, and the user is asked
static void external_launch(uint32_t view, const std::string& url, const std::string& from, bool user_gesture) {
  auto it = views.find(view);
  if (it == views.end() || !it->second || !it->second->browser) return;
  std::string page = it->second->browser->GetMainFrame()->GetURL().ToString();
  send_msg(make_msg(WV2_LAUNCH_EXTERNAL_URI, view, 0, {url, origin_of(from), user_gesture ? "1" : "0", origin_of(page)}));
}

static void page_window_watch(uint32_t view, ::Window win);

static void focus_log(View* v, const char* when);
class Client : public CefClient,
               public CefLifeSpanHandler,
               public CefDisplayHandler,
               public CefLoadHandler,
               public CefRequestHandler,
               public CefKeyboardHandler,
               public CefCommandHandler,
               public CefFocusHandler,
               public CefContextMenuHandler,
               public CefJSDialogHandler,
               public CefPermissionHandler,
               public CefDownloadHandler,
               public CefFrameHandler,
               public CefFindHandler,
               public CefDevToolsMessageObserver {
 public:
  explicit Client(uint32_t view) : view_(view) {}

  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }
  CefRefPtr<CefKeyboardHandler> GetKeyboardHandler() override { return this; }
  CefRefPtr<CefCommandHandler> GetCommandHandler() override { return this; }
  CefRefPtr<CefFocusHandler> GetFocusHandler() override { return this; }
  CefRefPtr<CefContextMenuHandler> GetContextMenuHandler() override { return this; }
  CefRefPtr<CefJSDialogHandler> GetJSDialogHandler() override { return this; }
  CefRefPtr<CefPermissionHandler> GetPermissionHandler() override { return this; }
  CefRefPtr<CefDownloadHandler> GetDownloadHandler() override { return this; }
  CefRefPtr<CefFrameHandler> GetFrameHandler() override { return this; }
  CefRefPtr<CefFindHandler> GetFindHandler() override { return this; }

  bool OnProcessMessageReceived(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                                CefProcessId, CefRefPtr<CefProcessMessage> message) override {
    if (!message) return false;
    std::string name = message->GetName().ToString();
    View* v = view();
    if (name == "wv2_window_close") {
      hlog("window_close view=%u", view_);
      // (a moment later: what the script did to the history before comes on another way)
      if (v && !v->hidden_extension_tab && !v->action_popup_view)
        CefPostDelayedTask(TID_UI, base::BindOnce(&window_close_asked, view_), 50);
      else if (browser) browser->GetHost()->CloseBrowser(false);   // a window of its own
      return true;
    }
    if (!v) return true;
    if (name == "wv2_user_gesture") {
      uint32_t fid = permission_frame_id_for_cef_frame(v, frame);
      uint64_t now = extension_steady_ms();
      {
        std::lock_guard<std::mutex> lock(v->gestures_lock);
        v->last_user_gesture = now;
        v->frame_gestures[fid] = now;
      }
      bool touch = message->GetArgumentList()->GetBool(0);
      hlog("user_gesture view=%u frame=%u touch=%d", view_, fid, touch);
      // X reports touches to Chromium only, not to page_clicked
      if (touch) send_msg(make_msg(WV2_GOT_FOCUS, view_, 0, {"0"}));
      return true;
    }
    if (name == "wv2_name_changed") {
      CefRefPtr<CefListValue> args = message->GetArgumentList();
      std::string new_name = args ? args->GetString(0).ToString() : "";
      auto it = frame ? v->frame_ids.find(frame_key(frame)) : v->frame_ids.end();
      if (it != v->frame_ids.end() && v->frame_names[it->second] != new_name) {
        uint32_t fid = it->second;
        v->frame_names[fid] = new_name;
        send_msg(make_msg(WV2_FRAME_NAME_CHANGED, view_, 0, {std::to_string(it->second), new_name}));
      }
      return true;
    }
    if (name != "wv2_perm_intent") return false;
    CefRefPtr<CefListValue> args = message->GetArgumentList();
    int kind = args ? args->GetInt(0) : 0;
    uint32_t fid = permission_frame_id_for_cef_frame(v, frame);
    hlog("permission_intent view=%u kind=%d frame=%u url=%.120s", view_, kind, fid,
         frame ? frame->GetURL().ToString().c_str() : "");
    record_permission_intent(v, kind, fid);
    return true;
  }

  View* view() {
    auto it = views.find(view_);
    return it == views.end() ? nullptr : it->second;
  }

  // CefLifeSpanHandler
  void OnBeforeDevToolsPopup(CefRefPtr<CefBrowser>, CefWindowInfo&, CefRefPtr<CefClient>& client,
                             CefBrowserSettings&, CefRefPtr<CefDictionaryValue>&, bool*) override {
    client = new DevToolsClient;
  }
  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    View* v = view();
    if (!v) return;
    v->browser = browser;
    if (v->hidden_extension_tab && v->hidden_close_requested) {
      hlog("hidden_tab_close_at_create id=%u", view_);
      browser->GetHost()->CloseBrowser(true);
      return;
    }
    hlog("browser_created view=%u hidden=%d", view_, v->hidden_extension_tab ? 1 : 0);
    v->devtools_registration = browser->GetHost()->AddDevToolsMessageObserver(this);
    if (!v->hidden_extension_tab) page_window_watch(view_, browser->GetHost()->GetWindowHandle());
    devtools_call(v, "Page.enable", nullptr, nullptr);
    if (!v->hidden_extension_tab) apply_profile_state(v);
    devtools_call(v, "Runtime.enable", nullptr, nullptr);
    CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
    p->SetString("name", "__wv2_binding");
    devtools_call(v, "Runtime.addBinding", p, nullptr);
    if (!v->hidden_extension_tab) apply_user_agent(v, v->user_agent);
    if (v->hidden_extension_tab) {
      register_hidden_extension_relay(v);
      for (const auto& kv : v->extensions) {
        if (kv.second.enabled) apply_extension_scripts(v, kv.first);
      }
      hlog("hidden_tab_created id=%u pending_scripts=%d", view_, v->hidden_pending_scripts);
      if (v->hidden_pending_scripts == 0) {
        extension_begin_hidden_navigation_by_id(view_);
      } else {
        CefPostDelayedTask(TID_UI, base::BindOnce(&extension_begin_hidden_navigation_by_id, view_), 1500);
      }
      return;
    }
    register_bootstrap(v);
    v->pending_setup++;
    devtools_then(v, "ServiceWorker.enable", nullptr, [this](bool ok, CefRefPtr<CefDictionaryValue>) {
      if (!ok) workers_listed(false);
    });
    CefPostDelayedTask(TID_UI, base::BindOnce(&Client::workers_listed, this, false), 3000);
    workers_auto_attach(v, "");
  }
  // The first list of service workers is there, or will not come: then every navigation counts as
  // one that a worker may answer
  bool workers_awaited_ = true;
  void workers_listed(bool known) {
    View* v = view();
    if (!v) return;
    if (known) v->workers_known = true;
    if (!workers_awaited_) return;
    workers_awaited_ = false;
    if (!known) hlog("workers_unknown view=%u", view_);
    if (v->pending_setup) v->pending_setup--;
    send_created(v);
  }

  bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, int, const CefString& url,
                     const CefString& target_frame_name,
                     CefLifeSpanHandler::WindowOpenDisposition, bool user_gesture,
                     const CefPopupFeatures& popup_features, CefWindowInfo&,
                     CefRefPtr<CefClient>& client, CefBrowserSettings&, CefRefPtr<CefDictionaryValue>&,
                     bool*) override {
    View* pv = view();
    if (pv && pv->hidden_extension_tab) return true;
    if (pv && !(pv->event_flags & 2048) && is_external_url(url.ToString())) {   // no window for it
      external_launch(view_, url.ToString(), frame ? frame->GetURL().ToString() : "", user_gesture);
      return true;
    }
    if (!pv || !(pv->event_flags & 2048)) {
      // no NewWindowRequested handler: a window of its own, as WebView2 opens one
      client = new Client(kPopupView);
      return false;
    }
    bool has_position = popup_features.xSet || popup_features.ySet;
    bool has_size = popup_features.widthSet || popup_features.heightSet;
    std::string visible = popup_features.isPopup ? "0" : "1";
    std::vector<std::string> fields = {
        unmap_file_url(url.ToString()), user_gesture ? "1" : "0",
        target_frame_name.ToString(),
        frame ? frame->GetName().ToString() : "",
        !frame ? "" : frame->IsMain() ? source_address(frame->GetURL().ToString())
                                      : unmap_file_url(frame->GetURL().ToString()),
        has_position ? "1" : "0", std::to_string(popup_features.x),
        std::to_string(popup_features.y), has_size ? "1" : "0",
        std::to_string(popup_features.width), std::to_string(popup_features.height),
        visible, visible, visible, visible
    };
    // The application may hold a deferral while it creates the WebView for the window (which
    // needs this thread), so the page does not wait: the window opens once it has answered.
    uint32_t view_id = view_;
    std::string target = url.ToString(), from = frame ? frame->GetURL().ToString() : "";
    int width = has_size && popup_features.widthSet ? popup_features.width : 0;
    int height = has_size && popup_features.heightSet ? popup_features.height : 0;
    request_async(make_msg(WV2_NEW_WINDOW, view_, 0, fields), [view_id, target, from, user_gesture, width, height](const Msg& reply) {
      if (reply.num(0) != 0) return;  // handled: the application's WebView, if any, loads it
      if (is_external_url(target)) {
        CefPostTask(TID_UI, base::BindOnce(&external_launch, view_id, target, from, user_gesture));
        return;
      }
      CefPostTask(TID_UI, base::BindOnce(&open_default_popup, view_id, target, width, height));
    });
    return true;
  }

  // CefJSDialogHandler
  bool OnJSDialog(CefRefPtr<CefBrowser>, const CefString& origin_url, JSDialogType dialog_type,
                  const CefString& message_text, const CefString& default_prompt_text,
                  CefRefPtr<CefJSDialogCallback> callback, bool& suppress_message) override {
    View* v = view();
    if (!v || !v->browser) return false;
    if (!(v->event_flags & 1)) {
      // AreDefaultScriptDialogsEnabled FALSE and no ScriptDialogOpening handler: no dialog
      if (v->event_flags & 4096) suppress_message = true;
      return false;
    }
    int kind = dialog_type == JSDIALOGTYPE_ALERT ? 0 : dialog_type == JSDIALOGTYPE_CONFIRM ? 1 : 2;
    std::string uri = origin_url.ToString();
    if (uri.empty()) uri = source_address(v->browser->GetMainFrame()->GetURL().ToString());
    request_async_ui(make_msg(WV2_SCRIPT_DIALOG, view_, 0,
                              {std::to_string(kind), uri, message_text.ToString(), default_prompt_text.ToString()}),
                     [callback, kind](const Msg& reply) {
                       callback->Continue(reply.num(0) != 0, kind == 2 ? reply.str(1) : "");
                     });
    return true;
  }

  bool OnBeforeUnloadDialog(CefRefPtr<CefBrowser>, const CefString& message_text, bool,
                            CefRefPtr<CefJSDialogCallback> callback) override {
    View* v = view();
    if (!v || !v->browser) return false;
    if (!(v->event_flags & 1)) {
      if (!(v->event_flags & 4096)) return false;
      callback->Continue(true, "");  // no dialog: the page may be left
      return true;
    }
    std::string uri = source_address(v->browser->GetMainFrame()->GetURL().ToString());
    request_async_ui(make_msg(WV2_SCRIPT_DIALOG, view_, 0, {"3", uri, message_text.ToString(), ""}),
                     [callback](const Msg& reply) { callback->Continue(reply.num(0) != 0, ""); });
    return true;
  }

  // CefPermissionHandler
  bool OnRequestMediaAccessPermission(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                                      const CefString& requesting_origin, uint32_t requested_permissions,
                                      CefRefPtr<CefMediaAccessCallback> callback) override {
    View* v = view();
    if (!v) return false;
    uint32_t frame_id = permission_frame_id_for_cef_frame(v, frame);
    bool screen = (requested_permissions & (CEF_MEDIA_PERMISSION_DESKTOP_VIDEO_CAPTURE |
                                            CEF_MEDIA_PERMISSION_DESKTOP_AUDIO_CAPTURE)) && (v->event_flags & 512);
    if (!screen && !(v->event_flags & 2)) return false;
    uint32_t view_id = view_;
    std::string origin = requesting_origin.ToString();
    // after ScreenCaptureStarting (screen sharing), PermissionRequested; with no handler for
    // that, the browser's default: refuse
    auto ask_permission = [view_id, frame_id, origin, requested_permissions, callback]() {
      auto vit = views.find(view_id);
      if (vit == views.end() || !vit->second || !(vit->second->event_flags & 2)) {
        callback->Cancel();
        return;
      }
      int kind = (requested_permissions & (CEF_MEDIA_PERMISSION_DEVICE_VIDEO_CAPTURE |
                                           CEF_MEDIA_PERMISSION_DESKTOP_VIDEO_CAPTURE)) ? 2 : 1;
      request_async_ui(make_msg(WV2_PERMISSION_REQUEST, view_id, 0,
                                {std::to_string(kind), origin, "1", std::to_string(frame_id)}),
                       [callback, requested_permissions](const Msg& reply) {
                         if (reply.num(0) == 1) callback->Continue(requested_permissions);
                         else callback->Cancel();
                       });
    };
    if (!screen) {
      ask_permission();
      return true;
    }
    std::string url = frame ? frame->GetURL().ToString() : "";
    request_async_ui(make_msg(WV2_SCREEN_CAPTURE_STARTING, view_, 0, {std::to_string(frame_id), url}),
                     [view_id, frame_id, callback, ask_permission](const Msg& reply) {
                       if (reply.num(0)) {
                         hlog("screen_capture cancelled view=%u frame=%u", view_id, frame_id);
                         callback->Cancel();
                         return;
                       }
                       ask_permission();
                     });
    return true;
  }

  bool OnShowPermissionPrompt(CefRefPtr<CefBrowser> browser, uint64_t, const CefString& requesting_origin,
                              uint32_t requested_permissions,
                              CefRefPtr<CefPermissionPromptCallback> callback) override {
    View* v = view();
    if (!v || !(v->event_flags & 2)) return false;
    // The renderer's note of which frame asked can come after the prompt: give it a moment
    CefRefPtr<Client> self(this);
    std::string origin = requesting_origin.ToString();
    CefPostDelayedTask(TID_UI, base::BindOnce([](CefRefPtr<Client> c, CefRefPtr<CefBrowser> b, std::string o,
                                                 uint32_t bits, CefRefPtr<CefPermissionPromptCallback> cb) {
      c->ShowPermissionPrompt(b, o, bits, cb, 0);
    }, self, browser, origin, requested_permissions, callback), 30);
    return true;
  }

  void ShowPermissionPrompt(CefRefPtr<CefBrowser> browser, const std::string& requesting_origin,
                            uint32_t requested_permissions, CefRefPtr<CefPermissionPromptCallback> callback,
                            int attempt) {
    View* v = view();
    if (!v) {
      callback->Continue(CEF_PERMISSION_RESULT_DISMISS);
      return;
    }
    int kind = wv2_permission_kind(requested_permissions);
    uint64_t now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    uint32_t frame_id = 0;
    bool have_intent = false;
    auto iit = v->permission_intents.find(kind);
    if (iit != v->permission_intents.end()) {
      auto& q = iit->second;
      while (!q.empty() && now > q.front().time + 5000) q.pop_front();
      // Chromium shows the prompts in the order the frames asked
      while (!q.empty()) {
        uint32_t candidate = q.front().frame;
        q.pop_front();
        if (candidate == 0 || v->frame_refs.count(candidate)) {
          frame_id = candidate;
          have_intent = true;
          break;
        }
      }
    }
    if (!have_intent && attempt < 3) {
      CefRefPtr<Client> self(this);
      CefPostDelayedTask(TID_UI, base::BindOnce([](CefRefPtr<Client> c, CefRefPtr<CefBrowser> b, std::string o,
                                                   uint32_t bits, CefRefPtr<CefPermissionPromptCallback> cb,
                                                   int a) { c->ShowPermissionPrompt(b, o, bits, cb, a); },
                                                self, browser, requesting_origin, requested_permissions,
                                                callback, attempt + 1), 50);
      return;
    }
    if (!have_intent) frame_id = permission_frame_for_origin(v, browser, requesting_origin);
    std::string uri = requesting_origin;
    if (frame_id) {
      CefRefPtr<CefFrame> req_frame = view_frame(v, frame_id);
      if (req_frame) {
        std::string frame_url = req_frame->GetURL().ToString();
        std::string frame_origin = extension_url_origin(frame_url);
        if (!frame_origin.empty()) {
          uri = frame_origin;
          if (uri.back() != '/') uri += '/';
        }
      }
    }
    hlog("permission_prompt view=%u origin=%s uri=%s bits=%u kind=%d frame=%u intent=%d", view_,
         requesting_origin.c_str(), uri.c_str(), requested_permissions, kind, frame_id,
         have_intent ? 1 : 0);
    request_async_ui(make_msg(WV2_PERMISSION_REQUEST, view_, 0, {std::to_string(kind), uri, "1", std::to_string(frame_id)}),
                     [callback](const Msg& reply) {
                       int state = (int)reply.num(0);
                       callback->Continue(state == 1 ? CEF_PERMISSION_RESULT_ACCEPT :
                                          state == 2 ? CEF_PERMISSION_RESULT_DENY : CEF_PERMISSION_RESULT_DISMISS);
                     });
  }

  // CefFrameHandler
  static std::string frame_key(CefRefPtr<CefFrame> frame) {
    if (!frame) return "";
    std::string id = frame->GetIdentifier().ToString();
    if (!id.empty() && id != "-4") return id;
    return std::to_string(reinterpret_cast<uintptr_t>(frame.get()));
  }
  // CEF makes up a name for an iframe without one
  static std::string frame_name(CefRefPtr<CefFrame> frame) {
    std::string name = frame->GetName().ToString();
    return name.rfind("<!--framePath", 0) == 0 ? "" : name;
  }
  static constexpr uint32_t kUnknownParent = UINT32_MAX;
  static uint32_t frame_parent(View* v, CefRefPtr<CefFrame> frame) {
    CefRefPtr<CefFrame> p = frame ? frame->GetParent() : nullptr;
    if (!p) return kUnknownParent;
    if (p->IsMain()) return 0;
    auto it = v->frame_ids.find(frame_key(p));
    return it != v->frame_ids.end() ? it->second : kUnknownParent;
  }
  static uint32_t parent_of(View* v, uint32_t id) {
    auto it = v->frame_parents.find(id);
    return it != v->frame_parents.end() ? it->second : 0;
  }
  // identifiers are the process and a token of the frame
  static bool parents_process(CefRefPtr<CefFrame> frame) {
    CefRefPtr<CefFrame> p = frame->GetParent();
    if (!p) return true;
    std::string a = frame->GetIdentifier().ToString(), b = p->GetIdentifier().ToString();
    return a.substr(0, a.find('-')) == b.substr(0, b.find('-'));
  }
  static bool navigating(View* v, uint32_t id) {
    auto it = v->frame_navs.find(id);
    return it != v->frame_navs.end() && it->second.pending;
  }
  static bool frame_may_be(View* v, const View::NewFrame& f, uint32_t id) {
    uint32_t parent = frame_parent(v, f.frame);
    return (parent == kUnknownParent || parent == parent_of(v, id)) && (navigating(v, id) || v->frame_orphans.count(id));
  }
  static std::deque<View::NewFrame>::iterator new_frame(View* v, const std::string& key) {
    auto f = v->new_frames.begin();
    while (f != v->new_frames.end() && f->key != key) ++f;
    return f;
  }

  static std::string frame_ident(View* v, uint32_t id) {
    for (const auto& kv : v->devtools_frames) if (kv.second == id) return kv.first;
    return "";
  }
  // It was taken for another iframe's: back to those not known
  std::deque<View::NewFrame>::iterator frame_unlink(View* v, const std::string& key) {
    uint32_t id = v->frame_ids[key];
    CefRefPtr<CefFrame> frame = v->frame_objects[key];
    hlog("frame_unlinked view=%u id=%u key=%s", view_, id, key.c_str());
    v->frame_ids.erase(key);
    v->frame_objects.erase(key);
    if (v->frame_identifiers[id] == key) {
      v->frame_refs.erase(id);
      v->frame_identifiers.erase(id);
      v->frame_orphans.insert(id);
      for (const auto& kv : v->frame_ids) {
        if (kv.second != id) continue;
        v->frame_orphans.erase(id);
        frame_use(v, id, kv.first, v->frame_objects[kv.first]);
        break;
      }
    }
    v->new_frames.push_back({frame, key});
    v->new_frames.back().fresh = false;
    return std::prev(v->new_frames.end());
  }

  // the new CefFrame is the known iframe's
  void frame_link(View* v, std::deque<View::NewFrame>::iterator f, uint32_t id, bool has_page = false) {
    CefRefPtr<CefFrame> frame = f->frame;
    std::string key = f->key;
    auto events = std::move(f->events);
    v->new_frames.erase(f);
    v->frame_ids[key] = id;   // the old one stays until it is destroyed
    v->frame_objects[key] = frame;
    v->frame_orphans.erase(id);
    // until its page is there the iframe is the old one: the navigation may come to nothing
    if (has_page || !events.empty() || !v->frame_refs.count(id)) frame_use(v, id, key, frame);
    // it takes the name its element has now: setting both together is how a page renames a frame
    std::string name = frame_name(frame);
    if (!name.empty() && name != v->frame_names[id]) {
      v->frame_names[id] = name;
      send_msg(make_msg(WV2_FRAME_NAME_CHANGED, view_, 0, {std::to_string(id), name}));
    }
    v->frame_load_failed.erase(id);
    hlog("frame_replaced view=%u id=%u key=%s", view_, id, key.c_str());
    // it says itself whose it is, once its page is there
    std::string token = random_token();
    v->hello_tokens[token] = {0, key};
    frame->ExecuteJavaScript("window.__wv2_hello && window.__wv2_hello('" + token + "')", "", 0);
    for (auto& event : events) event();
    frames_settled(v);
  }
  void frame_use(View* v, uint32_t id, const std::string& key, CefRefPtr<CefFrame> frame) {
    v->frame_refs[id] = frame;
    v->frame_identifiers[id] = key;
    mark_frame(v, id, frame);
  }

  // the new CefFrame is a new iframe's
  void frame_register(View* v, std::deque<View::NewFrame>::iterator f, const std::string& ident,
                      uint32_t known_parent = kUnknownParent) {
    CefRefPtr<CefFrame> frame = f->frame;
    std::string key = f->key;
    auto events = std::move(f->events);
    v->new_frames.erase(f);
    uint32_t id = v->next_frame_id++, parent = frame_parent(v, frame);
    if (parent == kUnknownParent) parent = known_parent == kUnknownParent ? 0 : known_parent;
    v->frame_ids[key] = id;
    v->frame_objects[key] = frame;
    v->frame_parents[id] = parent;
    if (!ident.empty()) v->devtools_frames[ident] = id;
    std::string name = frame_name(frame);
    v->frame_names[id] = name;
    hlog("frame_created view=%u id=%u key=%s frame=%s name=%s", view_, id, key.c_str(), ident.c_str(), name.c_str());
    frame_use(v, id, key, frame);
    // a frame inside an iframe is reported on its parent frame (ICoreWebView2Frame7)
    send_msg(make_msg(WV2_FRAME_CREATED, view_, 0,
        {std::to_string(id), name, frame->GetURL().ToString(), std::to_string(parent)}));
    for (auto& event : events) event();
    frames_settled(v);
  }

  // iframes kept because a new CefFrame could have been theirs
  void frames_settled(View* v) {
    place_calls(v);
    std::vector<uint32_t> gone;
    for (uint32_t id : v->frame_orphans)
      if (!frame_may_return(v, id)) gone.push_back(id);
    for (uint32_t id : gone) frame_gone(v, id);
  }
  // A crashed iframe has no CefFrame until it navigates, and its session stays attached
  static bool frame_may_return(View* v, uint32_t id) {
    for (const auto& f : v->new_frames) {
      uint32_t parent = frame_parent(v, f.frame);
      if (parent == kUnknownParent || parent == parent_of(v, id)) return true;
    }
    for (const auto& kv : v->frame_sessions) {
      auto it = v->devtools_frames.find(kv.second.target);
      if (it != v->devtools_frames.end() && it->second == id) return true;
    }
    return false;
  }
  void frame_gone(View* v, uint32_t id) {
    v->frame_orphans.erase(id);
    v->frame_names.erase(id);
    v->frame_refs.erase(id);
    v->frame_identifiers.erase(id);
    v->frame_parents.erase(id);
    v->frame_load_failed.erase(id);
    for (auto it = v->devtools_frames.begin(); it != v->devtools_frames.end();)
      it = it->second == id && id ? v->devtools_frames.erase(it) : std::next(it);
    frame_navs_end(v, id);
    send_msg(make_msg(WV2_FRAME_DESTROYED, view_, 0, {std::to_string(id)}));
  }

  // Without a word from DevTools: the only iframe it can be, or else (last) a new one
  void frame_settle(const std::string& key, bool last) {
    View* v = view();
    if (!v) return;
    auto f = new_frame(v, key);
    if (f == v->new_frames.end()) return;
    f->fresh = false;
    uint32_t candidate = 0, siblings = 0, only = 0, parent = frame_parent(v, f->frame);
    int candidates = 0;
    if (parent != kUnknownParent) {
      for (const auto& kv : v->frame_names) {
        if (parent_of(v, kv.first) != parent) continue;
        siblings++;
        only = kv.first;
        if (frame_may_be(v, *f, kv.first)) { candidates++; candidate = kv.first; }
      }
      if (last && candidates > 1) {
        // by where it went, if only one went there
        std::string url = f->frame->GetURL().ToString();
        int there = 0;
        for (const auto& kv : v->frame_names)
          if (frame_may_be(v, *f, kv.first) && v->frame_navs[kv.first].pending_url == url) { there++; candidate = kv.first; }
        if (there == 1) candidates = 1;
      }
      bool certain = last && candidates == 1;   // (a new iframe is known by now)
      if (!candidates && siblings == 1) { candidates = 1; candidate = only; }
      if (certain || (candidates == 1 && !parents_process(f->frame))) { frame_link(v, f, candidate); return; }
    }
    if (last) frame_register(v, f, "");
    else post_frame_hellos(v);
  }

  void frame_tree_event(const std::string& method, CefRefPtr<CefDictionaryValue> params) {
    View* v = view();
    if (!v || !params) return;
    std::string ident = params->GetString("frameId").ToString();
    auto known = v->devtools_frames.find(ident);
    if (method == "Page.frameStartedNavigating") {
      if (v->new_frames.empty()) return;
      auto f = std::prev(v->new_frames.end());
      if (!f->fresh || known == v->devtools_frames.end() || !known->second) return;
      uint32_t parent = frame_parent(v, f->frame);
      if (parent == kUnknownParent || parent == parent_of(v, known->second)) {
        std::string key = f->key;
        frame_link(v, f, known->second);
        v->last_linked = key;
      }
    } else if (method == "Page.frameAttached" && known == v->devtools_frames.end()) {
      auto p = v->devtools_frames.find(params->GetString("parentFrameId").ToString());
      uint32_t parent = p != v->devtools_frames.end() ? p->second : 0;
      // one process has one iframe on the way at a time, the last
      for (auto f = v->new_frames.end(); f != v->new_frames.begin();) {
        --f;
        uint32_t have = frame_parent(v, f->frame);
        if ((have != kUnknownParent && have != parent) || !parents_process(f->frame)) continue;
        frame_register(v, f, ident, parent);
        return;
      }
      // or it was just taken for a navigating iframe's
      if (!v->last_linked.empty() && v->frame_ids.count(v->last_linked)) {
        CefRefPtr<CefFrame> frame = v->frame_objects[v->last_linked];
        std::string key = v->last_linked;
        v->last_linked.clear();
        if (parents_process(frame) && frame_parent(v, frame) == parent)
          frame_register(v, frame_unlink(v, key), ident, parent);
      }
    }
  }

  void OnFrameCreated(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame) override {
    View* v = view();
    if (!v || !frame || frame->IsMain()) return;
    std::string key = frame_key(frame);
    if (key.empty() || v->frame_ids.count(key) || new_frame(v, key) != v->new_frames.end()) return;
    v->new_frames.push_back({frame, key});
    CefRefPtr<Client> self(this);
    CefPostTask(TID_UI, base::BindOnce([](CefRefPtr<Client> c, std::string k) { c->frame_settle(k, false); }, self, key));
    CefPostDelayedTask(TID_UI, base::BindOnce([](CefRefPtr<Client> c, std::string k) { c->frame_settle(k, true); },
                                              self, key), 2000);
  }
  void OnFrameAttached(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, bool) override {
    View* v = view();
    if (!v || !frame || frame->IsMain()) return;
    std::string key = frame_key(frame);
    auto it = v->frame_ids.find(key);
    if (it == v->frame_ids.end()) return;
    v->frame_refs[it->second] = frame;
    v->frame_identifiers[it->second] = frame->GetIdentifier().ToString();
    mark_frame(v, it->second, frame);
    std::string name = frame_name(frame);
    if (v->frame_names[it->second] != name) {
      v->frame_names[it->second] = name;
      send_msg(make_msg(WV2_FRAME_NAME_CHANGED, view_, 0, {std::to_string(it->second), name}));
    }
  }
  void OnFrameDestroyed(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame) override {
    View* v = view();
    if (!v || !frame || frame->IsMain()) return;
    std::string key = frame_key(frame);
    nav_gates_remove(view_, &key);
    auto unknown = new_frame(v, key);
    if (unknown != v->new_frames.end()) {
      v->new_frames.erase(unknown);
      frames_settled(v);
      return;
    }
    auto it = v->frame_ids.find(key);
    if (it == v->frame_ids.end()) return;
    uint32_t id = it->second;
    v->frame_ids.erase(it);
    v->frame_objects.erase(key);
    if (v->frame_identifiers[id] != key) {   // the last page's
      hlog("frame_alias_removed view=%u id=%u key=%s", view_, id, key.c_str());
      return;
    }
    // a navigation that came to nothing leaves the page that was there
    for (const auto& kv : v->frame_ids) {
      if (kv.second != id) continue;
      hlog("frame_kept view=%u id=%u key=%s", view_, id, kv.first.c_str());
      frame_use(v, id, kv.first, v->frame_objects[kv.first]);
      return;
    }
    if (v->failures_watched) {
      auto nav = v->frame_navs.find(id);
      v->gone_frames.push_front({v->frame_names[id], nav == v->frame_navs.end() ? "" : nav->second.current_url});
      if (v->gone_frames.size() > 64) v->gone_frames.pop_back();
    }
    if (frame_may_return(v, id)) {
      v->frame_refs.erase(id);
      v->frame_identifiers.erase(id);
      v->frame_load_failed.erase(id);
      v->frame_orphans.insert(id);
      hlog("frame_orphan view=%u id=%u", view_, id);
      return;
    }
    frame_gone(v, id);
  }

  // CefDownloadHandler
  bool OnBeforeDownload(CefRefPtr<CefBrowser>, CefRefPtr<CefDownloadItem> item,
                        const CefString& suggested_name,
                        CefRefPtr<CefBeforeDownloadCallback> callback) override {
    View* v = view();
    if (!v || v->hidden_extension_tab) return false;
    bool save_as = save_as_take(v, item->GetOriginalUrl().ToString(), item->GetURL().ToString());
    // always asked: the loader knows the profile's folder, and Windows' names for it
    std::string full_path = item->GetFullPath().ToString();
    if (full_path.empty()) full_path = suggested_name.ToString();
    // resumed, or started again by Chromium: it gets a new file
    download_file_forget({view_, item->GetId()});
    asked_downloads.insert({view_, item->GetId()});
    request_async_ui(make_msg(WV2_DOWNLOAD_STARTING, view_, 0,
                              {std::to_string(item->GetId()), item->GetURL().ToString(), suggested_name.ToString(),
                               full_path, std::to_string((long long)item->GetTotalBytes()),
                               item->GetMimeType().ToString(), item->GetContentDisposition().ToString(),
                               save_as ? "1" : "0"}),
                     [callback, view = view_, id = item->GetId()](const Msg& reply) {
                       hlog("download_answer id=%u cancel=%d dialog=%d path=%s", id, (int)reply.num(0), (int)reply.num(3),
                            reply.str(2).c_str());
                       const bool over = !asked_downloads.erase({view, id});   // cancelled meanwhile
                       if (over && reply.num(4)) remove_if_empty(reply.str(2));
                       if (over || reply.num(0) != 0) return;  // cancel: the callback is dropped without Continue
                       std::string path = reply.str(2);
                       if (path.empty() || path[0] != '/') {   // Chromium would write to a folder of its own
                         hlog("download_path_unusable %s", path.c_str());
                         return;
                       }
                       if (reply.num(4)) reserved_files[{view, id}] = {path, "", 0, 0};
                       callback->Continue(CefString(path.c_str()), reply.num(3) != 0);
                     });
    return true;
  }

  void OnDownloadUpdated(CefRefPtr<CefBrowser>, CefRefPtr<CefDownloadItem> item,
                         CefRefPtr<CefDownloadItemCallback> callback) override {
    if (!item) return;
    // also when the WebView is closed by now
    const std::pair<uint32_t, uint32_t> key{view_, item->GetId()};
    const bool ended = item->IsComplete() || item->IsCanceled();
    auto reserved = reserved_files.find(key);
    if (ended) asked_downloads.erase(key);
    if (reserved != reserved_files.end() && ended) {
      if (item->IsCanceled()) remove_if_empty(reserved->second.path);
      reserved_files.erase(reserved);
    }
    if (item->IsInterrupted()) download_part_show(key, item->GetFullPath().ToString());
    View* v = view();
    if (!v) return;
    if (callback) v->download_callbacks[item->GetId()] = callback;
    const bool paused = !ended && !item->IsInterrupted() && item->IsPaused();
    int state = item->IsComplete() ? 2 : (item->IsCanceled() || item->IsInterrupted() || paused) ? 1 : 0;
    bool can_resume = false;
    // (a resumed download keeps the reason, as on Edge)
    int interrupt = item->IsCanceled() ? 26 : paused ? 28 : download_reason(item->GetInterruptReason(), &can_resume);
    can_resume = paused || (item->IsInterrupted() && can_resume);
    if (item->IsInterrupted()) v->broken_downloads.insert(item->GetId());
    else v->broken_downloads.erase(item->GetId());
    if (state) hlog("download_end view=%u id=%u state=%d reason=%d bytes=%lld path=%s", view_, item->GetId(), state,
                    (int)item->GetInterruptReason(), (long long)item->GetReceivedBytes(), item->GetFullPath().ToString().c_str());
    send_msg(make_msg(WV2_DOWNLOAD_UPDATED, view_, 0,
        {std::to_string(item->GetId()), std::to_string(state),
         std::to_string((long long)item->GetReceivedBytes()),
         std::to_string((long long)item->GetTotalBytes()), std::to_string(interrupt),
         item->GetFullPath().ToString(), can_resume ? "1" : "0"}));
    if (ended || (item->IsInterrupted() && !can_resume))
      v->download_callbacks.erase(item->GetId());
  }

  void OnBeforeClose(CefRefPtr<CefBrowser>) override {
    View* v = view();
    if (!v) return;
    if (v->action_popup_view && v->action_popup_xid && watch_display) {
      XDestroyWindow(watch_display, v->action_popup_xid);
      XFlush(watch_display);
      v->action_popup_xid = 0;
    }
    extension_view_closed(view_);
    for (auto& n : v->notifications) {
      if (!n.second.os_id) continue;
      {
        std::lock_guard<std::mutex> lock(os_notify_index_lock);
        page_notify_index.erase(n.second.os_id);
      }
      os_notification_close(n.second.os_id);
    }
    {
      std::lock_guard<std::recursive_mutex> state(state_lock);
      views.erase(view_);
      response_contents_end(view_);
      nav_gates_remove(view_);
      delete v;
    }
    if (views.empty() && ipc_closed) CefQuitMessageLoop();
  }

  // CefDisplayHandler
  bool OnConsoleMessage(CefRefPtr<CefBrowser>, cef_log_severity_t level, const CefString& message,
                        const CefString& source, int line) override {
    hlog("console view=%u level=%d source=%s:%d msg=%s", view_, (int)level, source.ToString().c_str(),
         line, message.ToString().c_str());
    return false;
  }
  void OnTitleChange(CefRefPtr<CefBrowser>, const CefString& title) override {
    View* v = view();
    if (!v) return;
    error_page_shown(v);
    if (title.empty() && v->created_sent) title_ask(v);
    else title_tell(v, title.ToString());
  }
  void title_tell(View* v, const std::string& title) {
    // a page given as text has no address for the application, see source_address
    v->title = title.rfind("data:text/html;charset=utf-8;base64,", 0) == 0 ? "about:blank" : title;
    v->page_titled = true;
    send_msg(make_msg(WV2_TITLE_CHANGED, view_, 0, {v->title}));
  }
  // The title of a page that has none, or an empty one, is its address as Chromium shows it. CEF tells of it
  // only some time after the page has loaded.
  void title_ask(View* v) {
    CefRefPtr<Client> self(this);
    v->title_asked = true;
    devtools_then(v, "Target.getTargetInfo", nullptr,
                  [self, page = v->page_number](bool ok, CefRefPtr<CefDictionaryValue> answer) {
      View* v = self->view();
      if (!v || v->page_number != page) return;
      CefRefPtr<CefDictionaryValue> info = ok && answer ? answer->GetDictionary("targetInfo") : nullptr;
      std::string title = info ? info->GetString("title").ToString() : "";
      if (!title.empty()) self->title_tell(v, title);
      v->title_asked = false;
      v->page_titled = true;
      self->completion_ready(v);
    });
  }
  void OnAddressChange(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, const CefString& url) override {
    if (!frame->IsMain()) return;
    hlog("address view=%u url=%s", view_, url.ToString().c_str());
    View* v = view();
    if (!v) return;
    if (v->page_shown) {   // a new page, see OnLoadStart
      v->page_shown = false;
      return;
    }
    send_msg(make_msg(WV2_SOURCE_CHANGED, view_, 0, {source_address(url.ToString()), v->created_sent ? "0" : "1"}));
    history_report(v, true);
  }
  // ICoreWebView2Find: results of CefBrowserHost::Find
  void OnFindResult(CefRefPtr<CefBrowser>, int, int count, const CefRect&, int active_match_ordinal,
                    bool final_update) override {
    hlog("find_result view=%u count=%d ordinal=%d final=%d", view_, count, active_match_ordinal, final_update);
    send_msg(make_msg(WV2_FIND_RESULT, view_, 0, {std::to_string(count), std::to_string(active_match_ordinal),
                                                   final_update ? "1" : "0"}));
  }
  void OnStatusMessage(CefRefPtr<CefBrowser>, const CefString& value) override {
    send_msg(make_msg(WV2_STATUS_BAR_TEXT, view_, 0, {value.ToString()}));
  }
  void OnFaviconURLChange(CefRefPtr<CefBrowser>, const std::vector<CefString>& icon_urls) override {
    std::string url = icon_urls.empty() ? "" : icon_urls.front().ToString();
    View* v = view();
    if (v) v->favicon_url = url;
    send_msg(make_msg(WV2_FAVICON_URI, view_, 0, {url}));
  }
  bool OnCursorChange(CefRefPtr<CefBrowser>, CefCursorHandle cursor, cef_cursor_type_t type,
                      const CefCursorInfo&) override {
    send_msg(make_msg(WV2_CURSOR_CHANGED, view_, 0, {std::to_string((int)type)}));
    return false;
  }

  // CefLoadHandler
  // CEF tells of an error page before it is in the history, and not when it is
  void error_page_shown(View* v) {
    if (!v->error_shown) return;
    v->error_shown = false;
    if (history_place(v).second > 1) history_begin(v);
    history_report(v, true);
  }
  void OnLoadingStateChange(CefRefPtr<CefBrowser>, bool loading, bool, bool) override {
    View* v = view();
    if (!v) return;
    if (loading) return;   // the place would be the one GoBack goes to, which is not shown yet
    error_page_shown(v);
    history_report(v);
    // Nothing is on its way any more. A navigation that is still open got no end from Chromium.
    std::map<uint32_t, std::pair<uint64_t, uint64_t>> frames;
    for (const auto& f : v->frame_navs)
      if (f.second.coming || f.second.pending) frames[f.first] = {f.second.coming, f.second.pending};
    if (!v->nav_coming && !v->nav_pending && frames.empty()) return;
    CefRefPtr<Client> self(this);
    CefPostDelayedTask(TID_UI, base::BindOnce([](CefRefPtr<Client> self, uint64_t coming, uint64_t pending,
                                                    std::map<uint32_t, std::pair<uint64_t, uint64_t>> frames) {
      View* v = self->view();
      if (!v || !v->browser || v->browser->IsLoading()) return;
      if (coming && v->nav_coming == coming) { hlog("nav_lost id=%llu", (unsigned long long)coming); self->coming_gone(v); }
      if (pending && v->nav_pending == pending) { hlog("nav_lost id=%llu", (unsigned long long)pending); self->navigation_aborted(v); }
      for (const auto& f : frames) {
        auto it = v->frame_navs.find(f.first);
        if (it == v->frame_navs.end()) continue;
        const auto [frame_coming, frame_pending] = f.second;
        if (frame_coming && it->second.coming == frame_coming) {
          hlog("frame_nav_lost frame=%u id=%llu", f.first, (unsigned long long)frame_coming);
          self->frame_coming_gone(f.first, it->second);
        }
        if (frame_pending && it->second.pending == frame_pending) {
          hlog("frame_nav_lost frame=%u id=%llu", f.first, (unsigned long long)frame_pending);
          it->second.pending = 0;
          self->frame_nav_complete(f.first, frame_pending, false, ERR_CONNECTION_ABORTED);
        }
      }
    }, self, v->nav_coming, v->nav_pending, frames), 1000);
  }
  void OnLoadStart(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, TransitionType) override {
    View* v = view();
    if (v && frame && frame->IsMain()) {
      v->page_shown = v->created_sent;
      v->page_frame = frame_key(frame);
    }
    if (v && frame) {
      std::string key = frame->IsMain() ? "main" : frame_key(frame);
      if (nav_gate_shown(view_, key, frame->GetURL().ToString()))
        CefPostTask(TID_UI, base::BindOnce(&Client::navigation_blank, this, key));
    }
    if (v && frame && !v->hidden_extension_tab) profile_note_origin(v, frame->GetURL().ToString());
    if (!frame->IsMain()) {
      if (v) {
        auto unknown = new_frame(v, frame_key(frame));
        if (unknown != v->new_frames.end()) {
          CefRefPtr<Client> self(this);
          unknown->events.push_back([self, frame] { self->OnLoadStart(nullptr, frame, TT_LINK); });
          post_frame_hellos(v);
          return;
        }
        auto it = v->frame_ids.find(frame_key(frame));
        if (it != v->frame_ids.end()) {
          frame_use(v, it->second, it->first, frame);
          v->frame_load_failed.erase(it->second);
          v->frame_dom_sent.erase(it->second);
          if (v->hidden_extension_tab || !v->created_sent) return;
          View::FrameNav& nav = v->frame_navs[it->second];
          std::string url = frame->GetURL().ToString();
          if (nav.current) frame_nav_complete(it->second, nav.current, false, ERR_CONNECTION_ABORTED);
          // CEF does not announce some navigations, those to about: addresses: tell the
          // application now, too late for it to cancel. One announced before stays pending.
          const bool about = url.rfind("about:", 0) == 0;
          if (nav.coming && !(about && url != nav.coming_url) && same_page(url, nav.coming_url)) {
            nav.current = nav.coming;
            nav.coming = 0;
            hlog("frame_nav_came view=%u frame=%u id=%llu", view_, it->second, (unsigned long long)nav.current);
          } else if (!nav.pending || (about && url != nav.pending_url)) {
            nav.current = ++v->nav_next;
            hlog("frame_nav_late view=%u frame=%u id=%llu url=%s", view_, it->second,
                 (unsigned long long)nav.current, url.c_str());
            send_msg(make_msg(WV2_FRAME_NAVIGATION_STARTING, view_, 0,
                              {std::to_string(it->second), unmap_file_url(url), "0", "0",
                               std::to_string(nav.current)}));
          } else {
            frame_coming_gone(it->second, nav);
            nav.current = nav.pending;
            nav.pending = 0;
          }
          nav.current_url = url;
          send_msg(make_msg(WV2_FRAME_CONTENT_LOADING, view_, 0,
                            {std::to_string(it->second), std::to_string(nav.current)}));
        }
      }
      return;
    }
    if (v && v->created_sent) {
      completion_release(v);
      v->load_failed = v->page_dom = v->error_shown = v->page_titled = v->title_asked = false;
      v->page_number++;
      std::string url = frame->GetURL().ToString();
      const int replaced_status = v->page_status;
      // a file or a page given as text has none, though Chromium says 200
      v->page_status = url.rfind("http", 0) == 0 ? page_entry(v).status : 0;
      uint64_t replaced = 0;
      // CEF does not announce about:blank; a navigation still starting can be a later one
      bool unannounced = url.rfind("about:", 0) == 0 && (!v->nav_pending || url != v->nav_pending_url);
      if (v->nav_coming && !unannounced && same_page(url, v->nav_coming_url)) {
        replaced = v->nav_current;
        v->nav_current = v->nav_coming;
        v->nav_current_url = v->nav_coming_url;
        v->nav_coming = 0;
        hlog("nav_came view=%u id=%llu", view_, (unsigned long long)v->nav_current);
      } else if (v->nav_pending && !unannounced) {
        coming_gone(v);
        replaced = v->nav_current;
        v->nav_current = v->nav_pending;
        v->nav_current_url = v->nav_pending_url;
        v->nav_pending = 0;
      } else if (unannounced && v->page_blank) {
        replaced = v->nav_current;
        v->nav_current = 0;
      } else {
        if (!unannounced) hlog("nav_late view=%u url=%s", view_, url.c_str());
        // tell of it now, too late for the application to cancel
        replaced = v->nav_current;
        v->nav_current = ++v->nav_next;
        v->nav_current_url = url;
        send_msg(make_msg(WV2_NAVIGATION_STARTING, view_, 0,
                          {unmap_file_url(url), "0", "0", "2", std::to_string(v->nav_current)}));
      }
      v->page_blank = false;
      hlog("load_start view=%u id=%llu", view_, (unsigned long long)v->nav_current);
      history_begin(v);
      send_msg(make_msg(WV2_SOURCE_CHANGED, view_, 0, {source_address(url), "1"}));
      send_msg(make_msg(WV2_CONTENT_LOADING, view_, 0, {"0", std::to_string(v->nav_current)}));
      history_report(v, true);
      if (replaced) nav_complete(replaced, false, ERR_CONNECTION_ABORTED, replaced_status);
      if (v->browser) zoom_new_page(v);
    }
  }
  void frame_nav_complete(uint32_t frame, uint64_t id, bool ok, int status) {
    hlog("frame_nav_complete view=%u frame=%u id=%llu ok=%d status=%d", view_, frame, (unsigned long long)id, ok,
         status);
    send_msg(make_msg(WV2_FRAME_NAVIGATION_COMPLETED, view_, 0,
                      {std::to_string(frame), ok ? "1" : "0", std::to_string(status), std::to_string(id)}));
  }
  // The page of coming does not come after all
  void frame_coming_gone(uint32_t frame, View::FrameNav& nav) {
    uint64_t id = nav.coming;
    nav.coming = 0;
    if (id) frame_nav_complete(frame, id, false, ERR_CONNECTION_ABORTED);
  }
  // The navigations of a frame that is gone
  void frame_navs_end(View* v, uint32_t frame) {
    auto it = v->frame_navs.find(frame);
    if (it == v->frame_navs.end()) return;
    if (it->second.current) frame_nav_complete(frame, it->second.current, false, ERR_CONNECTION_ABORTED);
    frame_coming_gone(frame, it->second);
    if (it->second.pending) frame_nav_complete(frame, it->second.pending, false, ERR_CONNECTION_ABORTED);
    v->frame_navs.erase(it);
  }
  void frame_dom_loaded(View* v, uint32_t frame) {
    auto it = v->frame_navs.find(frame);
    // of a page whose navigation has ended, by another one: that one must not get the event
    if (it != v->frame_navs.end() && !it->second.current) return;
    send_msg(make_msg(WV2_FRAME_DOM_CONTENT_LOADED, view_, 0,
                      {std::to_string(frame), std::to_string(it != v->frame_navs.end() ? it->second.current : 0)}));
  }
  // NavigationCompleted for a main-frame navigation. http is the status of its page, if that had begun
  void nav_complete(uint64_t id, bool ok, int status, int http = 0) {
    if (status > 0) http = status;
    hlog("nav_complete view=%u id=%llu ok=%d status=%d", view_, (unsigned long long)id, ok, status);
    send_msg(make_msg(WV2_NAVIGATION_COMPLETED, view_, 0, {ok ? "1" : "0", std::to_string(status), std::to_string(id),
                                                         std::to_string(http)}));
  }
  // NavigationCompleted comes after DOMContentLoaded and the title. The two are told of on different ways, and with a
  // short page the end of loading is often here first: it waits then until the page's event is sent.
  void completion_hold(View* v, uint64_t id, bool ok, int status) {
    completion_release(v);
    v->completion_held = true;
    v->completion_id = id;
    v->completion_ok = ok;
    v->completion_status = status;
    completion_ready(v);
    if (!v->completion_held) return;
    CefRefPtr<Client> self(this);
    auto over = [self, id] {
      View* v = self->view();
      if (v && v->completion_held && v->completion_id == id) self->completion_release(v);
    };
    // The page answers this after the events it sent before. An error page is not there yet.
    if (ok) devtools_then(v, "Page.getLayoutMetrics", nullptr,
                          [self, over](bool, CefRefPtr<CefDictionaryValue>) {
      View* v = self->view();
      if (v && v->page_dom && v->title_asked) return;   // the title's answer is next
      over();
    });
    CefPostDelayedTask(TID_UI, base::BindOnce([](std::function<void()> f) { f(); }, std::function<void()>(over)), 1000);
  }
  void completion_ready(View* v) {
    if (!v->completion_held || !v->page_dom || v->title_asked) return;
    if (!v->page_titled) title_ask(v);
    else completion_release(v);
  }
  void completion_release(View* v) {
    if (!v->completion_held) return;
    v->completion_held = false;
    error_page_shown(v);
    nav_complete(v->completion_id, v->completion_ok, v->completion_status);
  }
  void OnLoadEnd(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, int status) override {
    View* v = view();
    if (!v || !v->created_sent) return;
    if (!frame->IsMain()) {
      auto unknown = new_frame(v, frame_key(frame));
      if (unknown != v->new_frames.end()) {
        CefRefPtr<Client> self(this);
        unknown->events.push_back([self, frame, status] { self->OnLoadEnd(nullptr, frame, status); });
        return;
      }
      auto it = v->frame_ids.find(frame_key(frame));
      if (it == v->frame_ids.end()) return;
      if (v->frame_load_failed.erase(it->second)) return;
      if (v->frame_dom_sent.insert(it->second).second)
        frame_dom_loaded(v, it->second);
      View::FrameNav& nav = v->frame_navs[it->second];
      if (uint64_t id = nav.current) {
        nav.current = 0;
        frame_nav_complete(it->second, id, true, status);
      }
      return;
    }
    const std::string page = frame_key(frame);
    hlog("load_end view=%u status=%d page=%d", view_, status, page == v->page_frame);
    // One that was replaced, also an error page, can end after the page there now has begun. In the same
    // process it ends before. An error page has a process of its own, and OnLoadStart does not tell of it.
    if (status == ERR_ABORTED) v->aborts_ended = v->aborts;
    if (page != v->page_frame) return;
    // a file or a page given as text has none, though Chromium says 200
    if (status > 0 && frame->GetURL().ToString().rfind("http", 0) != 0) status = 0;
    if (status == ERR_ABORTED) {
      uint64_t id = v->nav_current;
      v->nav_current = 0;
      // As in Edge the page ends well if another is on its way, and is aborted if it was stopped
      bool ok = (v->nav_pending || v->nav_coming) && v->stop_asked != id;
      if (id) nav_complete(id, ok, ok ? 0 : ERR_CONNECTION_ABORTED, v->page_status);
      return;
    }
    if (v->load_failed) {
      v->load_failed = false;
      return;  // OnLoadError already sent the completion for this navigation
    }
    uint64_t id = v->nav_current;
    v->nav_current = 0;
    if (!id) return;   // its navigation has ended, or it is a page the application is not told of
    completion_hold(v, id, status < 400, status);
  }
  static bool same_page(const std::string& a, const std::string& b) {
    return a.substr(0, a.find('#')) == b.substr(0, b.find('#'));
  }
  // The page of nav_coming does not come after all
  void coming_gone(View* v) {
    uint64_t id = v->nav_coming;
    v->nav_coming = 0;
    if (id) nav_complete(id, false, ERR_CONNECTION_ABORTED);
  }
  // The navigation that is starting ended before its page came
  void navigation_aborted(View* v) {
    uint64_t id = v->nav_pending;
    v->nav_pending = 0;
    nav_complete(id, false, nav_gate_cancelled_id(view_, "main", id) ? ERR_ABORTED : ERR_CONNECTION_ABORTED);
  }
  void OnLoadError(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, ErrorCode error, const CefString&,
                   const CefString& failed_url) override {
    View* v = view();
    if (!v || !v->created_sent) return;
    if (!frame->IsMain()) {
      auto unknown = new_frame(v, frame_key(frame));
      if (unknown != v->new_frames.end()) {
        CefRefPtr<Client> self(this);
        unknown->events.push_back([self, frame, error, url = failed_url.ToString()] {
          self->OnLoadError(nullptr, frame, error, "", url);
        });
        return;
      }
    }
    if (error == ERR_ABORTED) {
      // a cancelled or stopped navigation: complete it if it is the one we are tracking
      std::string url = failed_url.ToString();
      if (!frame->IsMain()) {
        auto it = v->frame_ids.find(frame_key(frame));
        auto nit = it == v->frame_ids.end() ? v->frame_navs.end() : v->frame_navs.find(it->second);
        if (nit == v->frame_navs.end()) return;
        View::FrameNav& nav = nit->second;
        uint64_t* id = nav.pending && url == nav.pending_url ? &nav.pending
                     : nav.coming && url == nav.coming_url ? &nav.coming
                     : nav.pending && same_page(url, nav.pending_url) ? &nav.pending
                     : nav.coming && same_page(url, nav.coming_url) ? &nav.coming
                     : nav.current && url == nav.current_url ? &nav.current : nullptr;
        if (!id) return;  // one the application cancelled: completed already
        // the end of the request can be here before navigation_answered is
        bool cancelled = nav_gate_cancelled_id(view_, frame_key(frame), *id);
        frame_nav_complete(it->second, *id, false, cancelled ? ERR_ABORTED : ERR_CONNECTION_ABORTED);
        *id = 0;
        return;
      }
      hlog("load_aborted view=%u url=%s pending=%llu current=%llu", view_, url.c_str(),
           (unsigned long long)v->nav_pending, (unsigned long long)v->nav_current);
      // For the page that is loading OnLoadEnd follows at once and tells of it. If it does not, this is a
      // navigation that has not begun. The address does not tell: a script may have changed the page's.
      uint64_t n = ++v->aborts;
      const bool cancelled = !v->cancelled_url.empty() && same_page(url, v->cancelled_url);
      if (cancelled) v->cancelled_url.clear();
      // (if it could be of another one with the same address, OnLoadingStateChange ends what is left)
      if (v->nav_coming && !cancelled && same_page(url, v->nav_coming_url) &&
          !(v->nav_current && same_page(url, v->nav_current_url)) &&
          !(v->nav_pending && same_page(url, v->nav_pending_url))) {
        coming_gone(v);
        return;
      }
      if (!v->nav_pending || (!url.empty() && url != v->nav_pending_url)) return;
      if (!v->nav_current) {
        navigation_aborted(v);
        return;
      }
      v->pending_abort = n;
      CefRefPtr<Client> self(this);
      auto none = [self, n, id = v->nav_pending] {
        View* v = self->view();
        if (v && v->nav_pending == id && v->aborts_ended != n) self->navigation_aborted(v);
        else if (v && v->pending_abort == n) v->pending_abort = 0;   // it was of the page
      };
      CefPostTask(TID_UI, base::BindOnce([](std::function<void()> f) { f(); }, std::function<void()>(none)));
      return;
    }
    if (!frame->IsMain()) {
      auto it = v->frame_ids.find(frame_key(frame));
      if (it == v->frame_ids.end()) return;
      v->frame_load_failed.insert(it->second);
      View::FrameNav& nav = v->frame_navs[it->second];
      if (nav.coming && failed_url.ToString() == nav.coming_url && failed_url.ToString() != nav.pending_url) {
        // the error page is of this one, and the navigation after it goes on
        if (nav.current) frame_nav_complete(it->second, nav.current, false, ERR_CONNECTION_ABORTED);
        uint64_t failed = nav.coming;
        nav.coming = nav.current = 0;
        frame_nav_complete(it->second, failed, false, error);
        return;
      }
      frame_coming_gone(it->second, nav);
      uint64_t id = nav.pending ? nav.pending : nav.current;
      if (nav.pending && nav.current)  // the page that was still loading is replaced by an error page
        frame_nav_complete(it->second, nav.current, false, ERR_CONNECTION_ABORTED);
      nav.pending = nav.current = 0;
      if (id) frame_nav_complete(it->second, id, false, error);
      return;
    }
    completion_release(v);
    v->load_failed = true;
    if (v->nav_current && frame->GetURL() == failed_url &&
        !(v->nav_pending && same_page(failed_url.ToString(), v->nav_pending_url)) &&
        !(v->nav_coming && same_page(failed_url.ToString(), v->nav_coming_url))) {
      // The connection ended in the middle of the page. What there is of it stays, without an error page.
      uint64_t id = v->nav_current;
      v->nav_current = 0;
      hlog("load_cut view=%u error=%d id=%llu", view_, (int)error, (unsigned long long)id);
      nav_complete(id, false, error, v->page_status);
      return;
    }
    if (v->nav_coming && same_page(failed_url.ToString(), v->nav_coming_url)) {
      // the error page is of this one, and the navigation after it goes on
      uint64_t next = v->nav_pending;
      v->nav_pending = v->nav_coming;
      v->nav_coming = 0;
      load_failed_page(v, frame, error, failed_url);
      v->nav_pending = next;
      return;
    }
    coming_gone(v);
    load_failed_page(v, frame, error, failed_url);
  }
  void load_failed_page(View* v, CefRefPtr<CefFrame> frame, int error, const CefString& failed_url) {
    uint64_t replaced = v->nav_pending ? v->nav_current : 0;
    uint64_t id = v->nav_pending ? v->nav_pending : v->nav_current;
    v->nav_pending = v->nav_current = 0;
    hlog("load_error view=%u error=%d url=%s id=%llu", view_, (int)error, frame->GetURL().ToString().c_str(),
         (unsigned long long)id);
    // CEF gives no address change for a page that failed: the error page stands for its address
    send_msg(make_msg(WV2_SOURCE_CHANGED, view_, 0, {source_address(failed_url.ToString()), "1"}));
    send_msg(make_msg(WV2_CONTENT_LOADING, view_, 0, {"1", std::to_string(id)}));
    if (replaced) nav_complete(replaced, false, ERR_CONNECTION_ABORTED, v->page_status);
    v->page_number++;
    v->page_status = 0;
    v->title_asked = false;
    v->page_titled = true;   // it always has one, and tells of it
    v->page_dom = false;
    v->error_shown = true;
    completion_hold(v, id, false, error);
  }

  // A link for another application (mailto: and the like). As in WebView2 it is a navigation that
  // starts and ends without a page, and the application gets LaunchingExternalUriScheme. What
  // is on the page stays, and goes on loading.
  void external_navigation(View* v, CefRefPtr<CefFrame> frame, CefRefPtr<CefRequest> request, const std::string& url,
                           bool user_gesture, bool is_redirect) {
    bool main = frame->IsMain(), from_application = main && v->nav_from_app;
    if (from_application) user_gesture = !is_redirect;   // Navigate; where a site sends it on to is not asked for
    uint32_t fid = 0;
    if (!main) {
      auto it = v->frame_ids.find(frame_key(frame));
      if (it != v->frame_ids.end()) fid = it->second;
    }
    Msg reply;
    // a redirect ends the navigation it belongs to
    uint64_t none = 0;
    uint64_t& pending = !is_redirect ? none : main ? v->nav_pending : fid ? v->frame_navs[fid].pending : none;
    uint64_t id = pending ? pending : ++v->nav_next;
    pending = 0;
    hlog("external_uri view=%u frame=%u id=%llu gesture=%d url=%s", view_, fid, (unsigned long long)id, user_gesture,
         url.c_str());
    bool cancel = false;
    if (main)
      cancel = !request_sync(make_msg(WV2_NAVIGATION_STARTING, view_, 0,
                                     {url, user_gesture ? "1" : "0", is_redirect ? "1" : "0", "2", std::to_string(id)}),
                             &reply, navigation_wait_ms) || reply.num(0) != 0;
    else if (fid)
      cancel = !request_sync(make_msg(WV2_FRAME_NAVIGATION_STARTING, view_, 0,
                                     {std::to_string(fid), url, user_gesture ? "1" : "0", is_redirect ? "1" : "0",
                                      std::to_string(id)}),
                             &reply, navigation_wait_ms) || reply.num(0) != 0;
    if (!cancel) external_launch(view_, url, from_application ? "" : frame->GetURL().ToString(), user_gesture);
    int error = cancel ? ERR_ABORTED : ERR_CONNECTION_ABORTED;
    if (main) nav_complete(id, false, error);
    else if (fid) frame_nav_complete(fid, id, false, error);
  }

  // CefRequestHandler
  bool OnBeforeBrowse(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, CefRefPtr<CefRequest> request,
                      bool user_gesture, bool is_redirect) override {
    View* v = view();
    if (!v) return false;
    if (v->hidden_extension_tab) {
      std::string raw_url = request->GetURL().ToString();
      std::string mapped = map_file_url(raw_url);
      if (mapped != raw_url) request->SetURL(mapped);
      return false;
    }
    if (!v->created_sent) return false;  // not the initial about:blank
    std::string raw_url = request->GetURL().ToString();
    // Navigate and its redirects; the next navigation that is not a redirect is the page's
    if (frame->IsMain() && !is_redirect) {
      v->nav_from_app = v->app_navigation;
      v->app_navigation = false;
    }
    if (is_external_url(raw_url)) {
      external_navigation(v, frame, request, raw_url, user_gesture, is_redirect);
      return true;
    }
    const std::string gate_key = frame->IsMain() ? "main" : frame_key(frame);
    if (is_redirect && nav_gate_cancelled(view_, gate_key)) return true;
    std::string mapped = map_file_url(raw_url);
    if (mapped != raw_url) {
      request->SetURL(mapped);
      raw_url = mapped;
    }
    std::string url = unmap_file_url(raw_url);
    if (!frame->IsMain()) url = source_address(raw_url);
    if (frame->IsMain() && !v->hidden_extension_tab) {
      std::lock_guard<std::mutex> glock(v->gestures_lock);
      v->last_user_gesture = 0;
      v->frame_gestures.clear();
    }
    if (!frame->IsMain()) {
      uint32_t fid = 0;
      std::string old_key = frame_key(frame);
      if (new_frame(v, old_key) != v->new_frames.end()) frame_settle(old_key, true);
      auto fit = v->frame_ids.find(old_key);
      if (fit != v->frame_ids.end()) fid = fit->second;
      if (!fid) return false;
      {
        std::string current_name = frame_name(frame);
        auto name_it = v->frame_names.find(fid);
        if (name_it == v->frame_names.end() || name_it->second != current_name) {
          v->frame_names[fid] = current_name;
          send_msg(make_msg(WV2_FRAME_NAME_CHANGED, view_, 0, {std::to_string(fid), current_name}));
        }
      }
      // one series of ids with the main frame's navigations; a redirect keeps its id
      View::FrameNav& nav = v->frame_navs[fid];
      uint64_t id = nav.pending;
      if (!is_redirect || !id) {
        if (id) {   // replaced, and Chromium did not give it up: its page comes, as for the main frame
          frame_coming_gone(fid, nav);
          nav.coming = id;
          nav.coming_url = nav.pending_url;
          hlog("frame_nav_coming view=%u frame=%u id=%llu", view_, fid, (unsigned long long)id);
        }
        id = ++v->nav_next;
      }
      nav.pending = id;
      nav.pending_url = raw_url;
      hlog("frame_before_browse view=%u frame=%u id=%llu url=%s", view_, fid, (unsigned long long)id, url.c_str());
      Msg ask = make_msg(WV2_FRAME_NAVIGATION_STARTING, view_, 0,
                         {std::to_string(fid), url, user_gesture ? "1" : "0", is_redirect ? "1" : "0",
                          std::to_string(id)});
      CefRefPtr<Client> self = this;
      auto cancelled = [self, fid, id] {
        View* v = self->view();
        auto it = v ? v->frame_navs.find(fid) : std::map<uint32_t, View::FrameNav>::iterator();
        if (!v || it == v->frame_navs.end() || it->second.pending != id) return;  // it ended meanwhile
        it->second.pending = 0;
        self->frame_nav_complete(fid, id, false, ERR_ABORTED);
      };
      return navigation_ask(ask, gate_key, raw_url, id, navigation_can_wait(v, request, raw_url),
                            [cancelled](bool cancel) { if (cancel) cancelled(); });
    }
    uint32_t transition = request->GetTransitionType();
    int nav_kind = 2;  // COREWEBVIEW2_NAVIGATION_KIND_NEW_DOCUMENT
    if (transition & TT_FORWARD_BACK_FLAG) nav_kind = 1;  // BACK_OR_FORWARD
    else if ((transition & TT_SOURCE_MASK) == TT_RELOAD) nav_kind = 0;  // RELOAD
    uint64_t id;
    if (is_redirect && v->nav_pending) {
      id = v->nav_pending;
    } else {
      // a new navigation replaces the one still starting; the page there loads on until the new one comes
      if (v->nav_pending) {
        coming_gone(v);
        if (v->pending_abort && v->pending_abort != v->aborts_ended) {
          navigation_aborted(v);
        } else {
          // Chromium tells of the end of one it gives up before it starts another. It did not: the page of
          // this one is on its way from the server to the window, and comes.
          v->nav_coming = v->nav_pending;
          v->nav_coming_url = v->nav_pending_url;
          v->nav_pending = 0;
          hlog("nav_coming view=%u id=%llu", view_, (unsigned long long)v->nav_coming);
        }
      }
      id = ++v->nav_next;
    }
    hlog("before_browse view=%u url=%s transition=%u kind=%d id=%llu", view_, url.c_str(), transition, nav_kind,
         (unsigned long long)id);
    v->nav_pending = id;
    v->nav_pending_url = raw_url;
    v->pending_abort = 0;
    v->cancelled_url.clear();
    // The navigation waits for the application's NavigationStarting handlers
    Msg ask = make_msg(WV2_NAVIGATION_STARTING, view_, 0,
                       {url, user_gesture ? "1" : "0", is_redirect ? "1" : "0",
                        std::to_string(nav_kind), std::to_string(id)});
    CefRefPtr<Client> self = this;
    auto answered = [self, id](bool cancel) {
      View* v = self->view();
      if (!v || v->nav_pending != id) return;  // stopped or replaced meanwhile
      if (cancel) {
        v->cancelled_url = v->nav_pending_url;
        v->nav_pending = 0;
        self->nav_complete(id, false, ERR_ABORTED);
      } else {
        apply_script_enabled(v);
      }
    };
    return navigation_ask(ask, gate_key, raw_url, id, navigation_can_wait(v, request, raw_url), answered);
  }

  // Whether the navigation is sure to make a request, which can wait for the application
  static bool navigation_can_wait(View* v, CefRefPtr<CefRequest> request, const std::string& url) {
    if (!navigation_has_request(url) || (request->GetTransitionType() & TT_FORWARD_BACK_FLAG)) return false;
    return url.rfind("http", 0) != 0 || !worker_possible(v, url);
  }

  // Asks the application about a navigation. True: it is cancelled, for OnBeforeBrowse
  bool navigation_ask(const Msg& ask, const std::string& key, const std::string& url, uint64_t id, bool can_wait,
                      std::function<void(bool)> answered) {
    if (is_hidden_extension_view_id(view_)) {   // an extension's, not the application's
      answered(false);
      return false;
    }
    auto gate = nav_gate_close(view_, key, id, url);
    if (!can_wait) {
      Msg reply;
      hlog("nav_wait_sync view=%u frame=%s id=%llu", view_, key.c_str(), (unsigned long long)id);
      bool cancel = request_sync(ask, &reply, navigation_wait_ms) && reply.num(0) != 0;
      nav_gate_answer(gate, cancel);
      cancel = nav_gate_cancelled(view_, key);   // or what it was redirected from, answered before
      if (cancel) {   // the browser refuses it
        std::lock_guard<std::mutex> lock(nav_gates_lock);
        gate->refused = true;
      }
      answered(cancel);
      return cancel;
    }
    CefRefPtr<Client> self = this;
    request_async(ask, [self, gate, key, answered](const Msg& reply) {
      bool cancel = reply.num(0) != 0;
      if (cancel) nav_gate_refuse(gate);
      // for the tests: the end of a cancelled request is there before the answer
      static const char* const late = getenv("WV2HOST_TEST_CANCEL_MS");
      CefPostDelayedTask(TID_UI, base::BindOnce(&Client::navigation_answered, self, key, gate, answered, cancel),
                         cancel && late ? atoi(late) : 0);
    });
    return false;
  }
  void navigation_answered(std::string key, std::shared_ptr<NavGate> gate, std::function<void(bool)> answered,
                           bool cancel) {
    answered(cancel);
    View* v = view();
    if (!cancel && v && v->script_sending) {
      v->script_waiting.push_back([gate] { nav_gate_answer(gate, false); });
      return;
    }
    nav_gate_answer(gate, cancel);
    if (!cancel) return;
    if (gate->shown && nav_gate_missed(view_, key, gate)) navigation_blank(key);
    // should there be no request after all, the navigation is stopped here
    else CefPostDelayedTask(TID_UI, base::BindOnce(&Client::navigation_stop_missed, this, key, gate), 500);
  }
  // Takes away a page the application cancelled
  void navigation_blank(const std::string& key) {
    View* v = view();
    if (!v || !v->browser) return;
    CefRefPtr<CefFrame> frame = key == "main" ? v->browser->GetMainFrame() : nullptr;
    auto it = v->frame_ids.find(key);
    if (!frame && it != v->frame_ids.end()) frame = v->frame_refs[it->second];
    hlog("navigation_blank view=%u frame=%s", view_, key.c_str());
    if (key == "main") v->page_blank = true;
    if (frame && frame->IsValid()) frame->LoadURL("about:blank");
  }
  void navigation_stop_missed(std::string key, std::shared_ptr<NavGate> gate) {
    View* v = view();
    if (!v || !v->browser || !nav_gate_missed(view_, key, gate)) return;
    hlog("nav_cancel_missed view=%u frame=%s id=%llu", view_, key.c_str(), (unsigned long long)gate->id);
    v->browser->StopLoad();
  }

  void OnRenderProcessTerminated(CefRefPtr<CefBrowser>, TerminationStatus status, int error_code,
                                 const CefString& error) override {
    View* v = view();
    hlog("renderer_gone view=%u status=%d code=%d %s", view_, status, error_code, error.ToString().c_str());
    if (!v) return;
    int reason = kReasonUnexpected, code = windows_exit_code(error_code & 0x7f);
    switch (status) {
      case TS_ABNORMAL_TERMINATION: reason = kReasonAbnormalExit; code = error_code; break;
      case TS_PROCESS_WAS_KILLED: reason = kReasonTerminated; break;
      case TS_PROCESS_CRASHED: reason = kReasonCrashed; break;
      case TS_PROCESS_OOM: reason = kReasonOutOfMemory; break;
      case TS_LAUNCH_FAILED: reason = kReasonLaunchFailed; code = error_code; break;
      case TS_INTEGRITY_FAILURE: reason = kReasonIntegrity; break;
      default: break;
    }
    send_process_failed(view_, kFailedRenderer, reason, code);
  }
  // Told again every few seconds while it lasts, as from WebView2; Chromium's own question
  // whether to end the page is not shown
  bool OnRenderProcessUnresponsive(CefRefPtr<CefBrowser>, CefRefPtr<CefUnresponsiveProcessCallback> callback) override {
    send_process_failed(view_, kFailedUnresponsive, kReasonUnresponsive, 0);
    callback->Wait();
    return true;
  }
  bool OnCertificateError(CefRefPtr<CefBrowser>, cef_errorcode_t cert_error, const CefString& request_url,
                          CefRefPtr<CefSSLInfo> ssl_info, CefRefPtr<CefCallback> callback) override {
    View* v = view();
    if (!v || !(v->event_flags & 32)) return false;
    int status = 0;
    switch (cert_error) {
      case ERR_CERT_COMMON_NAME_INVALID: status = 1; break;
      case ERR_CERT_DATE_INVALID: status = 2; break;
      case ERR_CERT_AUTHORITY_INVALID: status = 5; break;
      case ERR_CERT_REVOKED: status = 4; break;
      case ERR_CERT_INVALID: status = 5; break;
      default: status = 0; break;
    }
    std::vector<std::string> fields = {request_url.ToString(), std::to_string(status)};
    append_server_cert_fields(fields, ssl_info ? ssl_info->GetX509Certificate() : nullptr);
    request_async_ui(make_msg(WV2_SERVER_CERT_ERROR, view_, 0, std::move(fields)), [callback](const Msg& reply) {
      if (reply.num(0) == 0) callback->Continue();  // ALWAYS_ALLOW
      else callback->Cancel();
    });
    return true;
  }

  bool OnSelectClientCertificate(CefRefPtr<CefBrowser>, bool is_proxy, const CefString& host, int port,
                                 const X509CertificateList& certificates,
                                 CefRefPtr<CefSelectClientCertificateCallback> callback) override {
    View* v = view();
    if (!v || !(v->event_flags & 64)) return false;
    X509CertificateList certs = certificates;
    request_async_ui(make_msg(WV2_CLIENT_CERT_REQUEST, view_, 0,
                              {host.ToString(), std::to_string(port), is_proxy ? "1" : "0",
                               build_client_cert_blob(certificates)}),
                     [callback, certs](const Msg& reply) {
                       int cancel = static_cast<int>(reply.num(0));
                       int handled = static_cast<int>(reply.num(1));
                       int index = reply.fields.size() > 2 ? static_cast<int>(reply.num(2)) : -1;
                       if (!cancel && handled && index >= 0 && static_cast<size_t>(index) < certs.size())
                         callback->Select(certs[index]);
                       else
                         callback->Select(nullptr);
                     });
    return true;
  }

  bool GetAuthCredentials(CefRefPtr<CefBrowser>, const CefString& origin_url, bool is_proxy,
                          const CefString& host, int port, const CefString& realm,
                          const CefString& scheme, CefRefPtr<CefAuthCallback> callback) override {
    if (!callback) return false;
    std::string uri = origin_url.ToString();
    if (uri.empty()) uri = scheme.ToString() + "://" + host.ToString() + ":" + std::to_string(port) + "/";
    return extension_webrequest_auth_begin(view_, uri, host.ToString(), port, realm.ToString(),
                                           scheme.ToString(), is_proxy, callback);
  }

  CefRefPtr<CefResourceRequestHandler> GetResourceRequestHandler(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                                                                 CefRefPtr<CefRequest> request, bool is_navigation,
                                                                 bool is_download, const CefString& request_initiator,
                                                                 bool& disable_default) override {
    CefRefPtr<CefResourceRequestHandler> handler =
        address_request_handler(frame, request, is_navigation, request_initiator);
    if (!is_navigation || !request || !navigation_has_request(request->GetURL().ToString())) return handler;
    return new NavigationRequestHandler(
        view_, request->GetResourceType() == RT_MAIN_FRAME || !frame ? "main" : frame_key(frame), handler);
  }
  CefRefPtr<CefResourceRequestHandler> address_request_handler(CefRefPtr<CefFrame> frame, CefRefPtr<CefRequest> request,
                                                               bool is_navigation, const CefString& request_initiator) {
    std::string url = request->GetURL().ToString();
    if (url.rfind("chrome-extension://", 0) == 0 || url.rfind("wv2-extension://", 0) == 0) {
      hlog("extension_resource_request view=%u url=%s", view_, url.c_str());
      return new ExtensionUrlRequestHandler(url, request_initiator.ToString(),
                                           frame ? frame->GetURL().ToString() : "", is_navigation, false);
    }
    hlog("resource_request view=%u url=%s", view_, url.c_str());
    CEF_REQUIRE_IO_THREAD();
    std::lock_guard<std::recursive_mutex> state(state_lock);
    View* v = view();
    if (v) {
      std::vector<DnrRule> dnr_rules = extension_collect_dnr_rules(v, url);
      bool has_extension = false;
      for (const auto& kv : v->extensions) {
        if (kv.second.enabled && extension_runtimes.count(extension_runtime_key(v, kv.first))) {
          has_extension = true;
          break;
        }
      }
      bool blocking = false;
      for (const auto& kv : v->extensions) {
        if (!kv.second.enabled) continue;
        auto rit = extension_runtimes.find(extension_runtime_key(v, kv.first));
        if (rit == extension_runtimes.end()) continue;
        ExtensionRuntime* rt = rit->second.get();
        if (extension_has_permission(rt, "webRequestBlocking") &&
            extension_has_permission(rt, "webRequest") &&
            extension_host_permission_matches(rt, url)) {
          blocking = true;
          break;
        }
      }
      if (!dnr_rules.empty() || has_extension)
        return new DnrResourceRequestHandler(view_, std::move(dnr_rules), request_initiator.ToString(), blocking);
    }
    return create_view_resource_request_handler(view_, url,
                                                request ? web_resource_context_for_type(request->GetResourceType()) : 0);
  }

  // CefKeyboardHandler
  bool OnPreKeyEvent(CefRefPtr<CefBrowser>, const CefKeyEvent& e, CefEventHandle, bool*) override {
    View* v = view();
    if (!v || (e.type != KEYEVENT_RAWKEYDOWN && e.type != KEYEVENT_KEYUP) || !is_accelerator(e)) return false;
    Msg reply;
    if (!request_sync(make_msg(WV2_ACCELERATOR_KEY, view_, 0,
                               {e.type == KEYEVENT_RAWKEYDOWN ? "1" : "0", std::to_string(e.windows_key_code),
                                std::to_string(windows_modifiers(e.modifiers)), e.is_system_key ? "1" : "0"}),
                      &reply, 5000))
      return false;
    if (reply.num(0)) return true;                  // the application handled it
    // otherwise the page gets it, and the browser if the page does not use it and the application
    // allows that
    if (!(v = view())) return false;
    bool browser_key = reply.fields.size() > 1 ? reply.num(1) != 0 : v->accelerator_keys;
    hlog("accelerator view=%u type=%d key=%d modifiers=%x browser=%d", view_, e.type, e.windows_key_code, e.modifiers, browser_key);
    if (browser_key) v->page_only_keys.erase(e.windows_key_code);
    else v->page_only_keys.insert(e.windows_key_code);
    return false;
  }
  // The page did not use the key: true keeps the browser from doing so
  bool OnKeyEvent(CefRefPtr<CefBrowser>, const CefKeyEvent& e, CefEventHandle) override {
    View* v = view();
    if (v && e.type == KEYEVENT_RAWKEYDOWN && is_accelerator(e)) {
      hlog("accelerator_unused view=%u key=%d", view_, e.windows_key_code);
      focus_log(v, "key");
    }
    return v && e.type == KEYEVENT_RAWKEYDOWN && v->page_only_keys.count(e.windows_key_code);
  }

  // CefCommandHandler: what the browser is about to do for a key, or for the wheel with Ctrl
  bool OnChromeCommand(CefRefPtr<CefBrowser> browser, int command, cef_window_open_disposition_t) override {
    static const std::set<int> devtools = {
        cef_id_for_command_id_name("IDC_DEV_TOOLS"), cef_id_for_command_id_name("IDC_DEV_TOOLS_CONSOLE"),
        cef_id_for_command_id_name("IDC_DEV_TOOLS_DEVICES"), cef_id_for_command_id_name("IDC_DEV_TOOLS_INSPECT"),
        cef_id_for_command_id_name("IDC_DEV_TOOLS_TOGGLE")};
    static const int zoom_plus = cef_id_for_command_id_name("IDC_ZOOM_PLUS"),
                     zoom_minus = cef_id_for_command_id_name("IDC_ZOOM_MINUS"),
                     zoom_normal = cef_id_for_command_id_name("IDC_ZOOM_NORMAL");
    View* v = view();
    if (!v || v->hidden_extension_tab) return false;
    hlog("browser_command view=%u id=%d", view_, command);
    if (devtools.count(command)) return !v->devtools_enabled;
    // Chromium's own windows, tabs and pages, like a new window for Ctrl+N, history, downloads,
    // bookmarks or the task manager: a WebView has none
    int base = command - (cef_id_for_command_id_name("IDC_NEW_WINDOW") - IDC_NEW_WINDOW);
    if ((base >= 34000 && base < 35000) || (base >= 40000 && base < 50000)) return true;
    // the home page, bookmarks, a page's source in a tab, the address and tool bars
    if (base == IDC_HOME || base == IDC_OPEN_CURRENT_URL || base == IDC_BOOKMARK_THIS_TAB || base == IDC_VIEW_SOURCE ||
        (base >= 39000 && base < 40000))
      return true;
    if (command != zoom_plus && command != zoom_minus && command != zoom_normal) return false;
    if (!v->zoom_control) return true;
    CefPostTask(TID_UI, base::BindOnce(&Client::zoom_report, this));   // once it is done
    if (command != zoom_normal && !v->scale_level) return false;
    double level = v->zoom_level;   // the application's zoom, not Chromium's default
    if (command != zoom_normal) level = zoom_step(browser->GetHost()->GetZoomLevel() - v->scale_level, command == zoom_plus);
    browser->GetHost()->SetZoomLevel(level + v->scale_level);
    return true;
  }
  void zoom_report() {
    View* v = view();
    if (!v || !v->browser) return;
    double level = v->browser->GetHost()->GetZoomLevel() - v->scale_level;
    if (fabs(level - v->zoom_reported) < 1e-4) return;
    v->zoom_reported = level;
    char factor[32];
    snprintf(factor, sizeof(factor), "%.6g", pow(1.2, level));
    hlog("zoom_changed view=%u factor=%s", view_, factor);
    send_msg(make_msg(WV2_ZOOM_CHANGED, view_, 0, {factor}));
  }
  // A new page has the application's zoom, whatever Chromium remembers for its site
  void zoom_new_page(View* v) {
    CefRefPtr<CefBrowserHost> host = v->browser->GetHost();
    const double level = v->zoom_level + v->scale_level;
    if (fabs(host->GetZoomLevel() - level) >= 1e-4) host->SetZoomLevel(level);
    zoom_report();
  }
  // Chromium's next factor for Ctrl+Plus and Ctrl+Minus, counted without the scale
  static double zoom_step(double level, bool in) {
    static const double factors[] = {0.25, 1 / 3.0, 0.5, 2 / 3.0, 0.75, 0.8, 0.9, 1, 1.1, 1.25, 1.5, 1.75, 2, 2.5, 3, 4, 5};
    const double now = pow(1.2, level);
    double next = now;
    for (double f : factors) {
      if (in && f > now + 1e-3) return log(f) / log(1.2);
      if (!in && f < now - 1e-3) next = f;
    }
    return log(next) / log(1.2);
  }

  // CefFocusHandler
  void OnTakeFocus(CefRefPtr<CefBrowser>, bool next) override {
    send_msg(make_msg(WV2_TAKE_FOCUS, view_, 0, {next ? "1" : "0"}));
  }
  // Chromium raises this for what the application asked for, for a page that loads, for a new browser
  // and for a mouse pointer over the page when its window is activated. Only a click is the user's
  // choice, and page_clicked reports that.
  // A browser that takes the focus by itself, as a new one and one that loads a page, would also take
  // the keyboard and have the window manager activate its window
  bool OnSetFocus(CefRefPtr<CefBrowser>, FocusSource source) override {
    hlog("focus_wanted view=%u source=%d asked=%d", view_, source, focus_given);
    return xi_opcode && !focus_given && source == FOCUS_SOURCE_NAVIGATION && view();
  }
  void OnGotFocus(CefRefPtr<CefBrowser>) override {
    hlog("focus_got view=%u", view_);
    send_msg(make_msg(WV2_GOT_FOCUS, view_, 0, {xi_opcode ? "1" : "0"}));
  }

  // CefContextMenuHandler
  void OnBeforeContextMenu(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                           CefRefPtr<CefContextMenuParams> params,
                           CefRefPtr<CefMenuModel> model) override {
    View* v = view();
    if (!v) return;
    v->menu_x = params->GetXCoord();
    v->menu_y = params->GetYCoord();
    v->menu_link_url = params->GetUnfilteredLinkUrl().ToString();
    v->menu_source_url = params->GetSourceUrl().ToString();
    if (!v->devtools_enabled) {
      static const int inspect = cef_id_for_command_id_name("IDC_CONTENT_CONTEXT_INSPECTELEMENT");
      model->Remove(inspect);
      size_t n = model->GetCount();
      if (n && model->GetTypeAt(n - 1) == MENUITEMTYPE_SEPARATOR) model->RemoveAt(n - 1);
    }
    if (!v->context_menus) {
      v->extension_menu_icons.clear();
      v->context_menu_actions.clear();
      model->Clear();
      return;
    }
    extension_add_context_menus(v, frame, params, model);
    if (v->event_flags & 8) {
      Msg reply;
      std::string menu_blob;
      serialize_menu_model(model, menu_blob);
      if (request_sync(make_msg(WV2_CONTEXT_MENU_REQUEST, view_, 0,
              {std::to_string(std::lround(params->GetXCoord() / v->scale())),   // in units, as WebView2
               std::to_string(std::lround(params->GetYCoord() / v->scale())),
               params->GetPageUrl().ToString(), params->GetFrameUrl().ToString(),
               params->IsEditable() ? "1" : "0", (frame && frame->IsMain()) ? "1" : "0",
               params->GetLinkUrl().ToString(), std::string(),
               params->GetSourceUrl().ToString(), params->GetSelectionText().ToString(), menu_blob,
               std::to_string(static_cast<int>(params->GetMediaType()))}),
              &reply, 60000)) {
        if (reply.num(0) != 0) {
          int selected = static_cast<int>(reply.num(1));
          model->Clear();
          if (selected >= 0) CefPostTask(TID_UI, base::BindOnce(&execute_context_menu_command, view_, selected));
          return;
        }
        if (reply.fields.size() > 2 && !reply.str(2).empty())
          rebuild_menu_model(model, reply.str(2));
      }
    }
    if (!v->context_menus) {
      v->extension_menu_icons.clear();
      v->context_menu_actions.clear();
      model->Clear();
      return;
    }
    v->context_menu_actions.clear();
    std::set<int> extension_command_ids;
    for (const auto& kv : v->extension_menu_commands) extension_command_ids.insert(kv.first);
    std::vector<ContextMenuOverlayNode> nodes = context_menu_nodes_from_model(
        model, v->extension_menu_icons, extension_command_ids, &v->context_menu_actions, 0);
    if (!nodes.empty()) {
      int root_x = params ? to_pixels(params->GetXCoord()) : 0;
      int root_y = params ? to_pixels(params->GetYCoord()) : 0;
      int parent_x = 0, parent_y = 0;
      Window child = 0;
      if (watch_display && v->parent_xid &&
          XTranslateCoordinates(watch_display, v->parent_xid,
                                DefaultRootWindow(watch_display), 0, 0,
                                &parent_x, &parent_y, &child)) {
        root_x += parent_x;
        root_y += parent_y;
      }
      if (context_menu_overlay_show(v->id, std::move(nodes), root_x, root_y))
        model->Clear();
    }
  }

  bool OnContextMenuCommand(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                            CefRefPtr<CefContextMenuParams> params, int command_id, EventFlags) override {
    View* v = view();
    if (v && params && command_id == IDC_CONTENT_CONTEXT_SAVELINKAS) save_as_chosen(v, v->menu_link_url);
    if (v && params && (command_id == IDC_CONTENT_CONTEXT_SAVEIMAGEAS || command_id == IDC_CONTENT_CONTEXT_SAVEAVAS))
      save_as_chosen(v, v->menu_source_url);
    if (v && extension_dispatch_menu_command(v, command_id)) return true;
    if (command_id >= 26500) {
      send_msg(make_msg(WV2_CONTEXT_MENU_COMMAND, view_, 0, {std::to_string(command_id)}));
      return true;
    }
    return false;
  }

  // CefDevToolsMessageObserver
  void OnDevToolsMethodResult(CefRefPtr<CefBrowser>, int message_id, bool success, const void* result,
                              size_t size) override {
    View* v = view();
    if (!v) return;
    method_result(v, message_id, success, std::string(static_cast<const char*>(result), size), false);
  }

  // A command the browser process answers itself (ServiceWorker.enable, for one) can be
  // answered while ExecuteDevToolsMethod is still running, before its caller recorded the
  // id: a result nobody waits for is tried again from a later task, once.
  static void method_result_retry(uint32_t view_id, int message_id, bool success, std::string text) {
    auto it = views.find(view_id);
    if (it == views.end() || !it->second->client) return;
    it->second->client->method_result(it->second, message_id, success, text, true);
  }

  void method_result(View* v, int message_id, bool success, const std::string& text, bool retried) {
    auto cb = v->cdp_callbacks.find(message_id);
    if (cb != v->cdp_callbacks.end()) {
      auto fn = std::move(cb->second);
      v->cdp_callbacks.erase(cb);
      fn(success, text);
      return;
    }
    if (!success) fprintf(stderr, "wv2host: devtools call %d failed: %s\n", message_id, text.c_str());
    auto eval_req = v->ext_eval_requests.find(message_id);
    if (eval_req != v->ext_eval_requests.end()) {
      View::ExtEvalRequest er = eval_req->second;
      v->ext_eval_requests.erase(eval_req);
      bool ok = false;
      std::string value_json = "undefined";
      std::string error;
      if (success) {
        CefRefPtr<CefValue> parsed = CefParseJSON(text, JSON_PARSER_RFC);
        if (parsed && parsed->GetType() == VTYPE_DICTIONARY) {
          CefRefPtr<CefDictionaryValue> pd = parsed->GetDictionary();
          if (pd && pd->HasKey("exceptionDetails")) {
            error = "Script execution failed";
            CefRefPtr<CefDictionaryValue> ex = pd->GetDictionary("exceptionDetails");
            if (ex) {
              CefRefPtr<CefDictionaryValue> exception = ex->GetDictionary("exception");
              if (exception) {
                std::string desc = exception->GetString("description").ToString();
                if (!desc.empty()) error = desc;
              }
              if (error.empty()) error = ex->GetString("text").ToString();
            }
          } else {
            ok = true;
            CefRefPtr<CefDictionaryValue> result = pd ? pd->GetDictionary("result") : nullptr;
            if (result && result->HasKey("value")) {
              CefRefPtr<CefValue> val = result->GetValue("value");
              if (val) value_json = CefWriteJSON(val, JSON_WRITER_DEFAULT).ToString();
            }
          }
        } else {
          error = "Invalid evaluation result";
        }
      } else {
        error = text.empty() ? "evaluation failed" : text;
      }
      if (ok) extension_resolve_context(er.background, er.runtime_key, er.view, er.frame, er.req, true, value_json);
      else extension_reject_context(er.background, er.runtime_key, er.view, er.frame, er.req, error.empty() ? "script error" : error);
      return;
    }
    auto ext_req = v->extension_script_requests.find(message_id);
    if (ext_req != v->extension_script_requests.end()) {
      std::string ext_id = ext_req->second;
      v->extension_script_requests.erase(ext_req);
      if (success) {
        std::string identifier;
        CefRefPtr<CefValue> parsed = CefParseJSON(text, JSON_PARSER_RFC);
        if (parsed && parsed->GetType() == VTYPE_DICTIONARY)
          identifier = parsed->GetDictionary()->GetString("identifier").ToString();
        auto ext = v->extensions.find(ext_id);
        if (ext != v->extensions.end() && !identifier.empty())
          ext->second.script_ids.push_back(identifier);
        document_script_added(v, message_id, identifier);
      } else {
        document_script_added(v, message_id, "");
      }
      if (v->hidden_extension_tab && v->hidden_pending_scripts > 0) {
        v->hidden_pending_scripts--;
        if (v->hidden_pending_scripts == 0 && v->hidden_navigate_pending)
          extension_begin_hidden_navigation_by_id(view_);
      }
      return;
    }
    auto doc = v->document_script_requests.find(message_id);
    if (doc != v->document_script_requests.end()) {
      uint32_t req = doc->second;
      v->document_script_requests.erase(doc);
      std::string identifier;
      CefRefPtr<CefValue> parsed = CefParseJSON(text, JSON_PARSER_RFC);
      if (success && parsed && parsed->GetType() == VTYPE_DICTIONARY)
        identifier = parsed->GetDictionary()->GetString("identifier").ToString();
      if (!req) {
        v->bootstrap_id = identifier;
        if (v->pending_setup) v->pending_setup--;
        send_created(v);
      } else {
        document_script_added(v, message_id, identifier);
        send_msg(make_msg(WV2_REPLY, view_, req, {identifier}));
      }
      return;
    }
    auto it = v->script_requests.find(message_id);
    if (it != v->script_requests.end()) hlog("script_result view=%u req=%u", v->id, it->second);
    if (it != v->script_requests.end()) {
      uint32_t req = it->second;
      v->script_requests.erase(it);
      send_script_result(req, success, text);
      return;
    }
    auto cit = v->cdp_requests.find(message_id);
    if (cit != v->cdp_requests.end()) {
      uint32_t req = cit->second;
      v->cdp_requests.erase(cit);
      send_msg(make_msg(WV2_CDP_RESULT, view_, req, {success ? "1" : "0", text}));
      return;
    }
    auto pit = v->capture_requests.find(message_id);
    if (pit != v->capture_requests.end()) {
      const View::Capture capture = pit->second;
      const uint32_t req = capture.req;
      v->capture_requests.erase(pit);
      if (!success) {
        send_msg(make_msg(WV2_CAPTURE_RESULT, view_, req, {"0", text}));
        return;
      }
      CefRefPtr<CefValue> parsed = CefParseJSON(text, JSON_PARSER_RFC);
      std::string encoded;
      if (parsed && parsed->GetType() == VTYPE_DICTIONARY) {
        CefRefPtr<CefDictionaryValue> d = parsed->GetDictionary();
        if (d && d->HasKey("data")) encoded = d->GetString("data").ToString();
      }
      if (encoded.empty()) {
        send_msg(make_msg(WV2_CAPTURE_RESULT, view_, req, {"0", "no image data"}));
        return;
      }
      CefRefPtr<CefBinaryValue> binary = CefBase64Decode(encoded);
      std::string bytes;
      if (binary) {
        bytes.resize(binary->GetSize());
        if (!bytes.empty()) binary->GetData(bytes.data(), bytes.size(), 0);
      }
      if (capture.scale != 1) bytes = scale_png(bytes, capture.scale, capture.jpeg);
      send_msg(make_msg(WV2_CAPTURE_RESULT, view_, req, {bytes.empty() ? "0" : "1", bytes}));
      return;
    }
    if (!retried) CefPostTask(TID_UI, base::BindOnce(&Client::method_result_retry, v->id, message_id, success, text));
  }

  // worker sessions and their replies are handled here; the rest goes on to the events below
  bool OnDevToolsMessage(CefRefPtr<CefBrowser>, const void* message, size_t size) override {
    View* v = view();
    if (!v) return false;
    std::string text(static_cast<const char*>(message), size);
    return workers_devtools_message(v, text);
  }

  void OnDevToolsEvent(CefRefPtr<CefBrowser>, const CefString& method, const void* params, size_t size) override {
    CEF_REQUIRE_UI_THREAD();
    std::lock_guard<std::recursive_mutex> state(state_lock);
    std::string m = method.ToString();
    std::string params_text(static_cast<const char*>(params), size);
    if (m.rfind("ServiceWorker.", 0) == 0) {
      View* v = view();
      if (v && m == "ServiceWorker.workerRegistrationUpdated") {
        worker_origins_note(v, params_text);
        workers_listed(true);
      }
      if (!v || !v->app_watches_workers) return;
    }
    send_msg(make_msg(WV2_CDP_EVENT, view_, 0, {m, params_text, ""}));
    devtools_event(m, params_text);
  }

  // an event of the page's session, or of an iframe's with its script contexts renumbered
  void devtools_event(const std::string& m, const std::string& params_text) {
    std::lock_guard<std::recursive_mutex> state(state_lock);
    if (m == "frames settled") {
      if (View* v = view()) frames_settled(v);
      return;
    }
    if (m == "Page.frameAttached" || m == "Page.frameStartedNavigating") {
      CefRefPtr<CefValue> parsed = CefParseJSON(params_text, JSON_PARSER_RFC);
      if (parsed && parsed->GetType() == VTYPE_DICTIONARY) frame_tree_event(m, parsed->GetDictionary());
      return;
    }
    if (m == "Page.domContentEventFired") {
      View* dv = view();
      if (dv) error_page_shown(dv);
      if (dv && dv->created_sent && !dv->page_titled) {
        // one that is shown again, by GoBack or Reload, does not tell of its title
        std::string title = page_entry(dv).title;
        if (!title.empty()) title_tell(dv, title);
      }
      uint64_t id = !dv ? 0 : dv->completion_held ? dv->completion_id : dv->nav_current;
      send_msg(make_msg(WV2_DOM_CONTENT_LOADED, view_, 0, {std::to_string(id)}));
      if (dv) {
        dv->page_dom = true;
        completion_ready(dv);
      }
    } else if (m == "Runtime.executionContextCreated") {
      CefRefPtr<CefValue> parsed = CefParseJSON(params_text, JSON_PARSER_RFC);
      if (parsed && parsed->GetType() == VTYPE_DICTIONARY) {
        CefRefPtr<CefDictionaryValue> pd = parsed->GetDictionary();
        CefRefPtr<CefDictionaryValue> context = pd ? pd->GetDictionary("context") : nullptr;
        if (context) {
          int context_id = context->GetInt("id");
          std::string name = context->GetString("name").ToString();
          uint32_t frame_id = 0;
          View* v = view();
          CefRefPtr<CefDictionaryValue> aux = context->GetDictionary("auxData");
          std::string frame_ident = aux ? aux->GetString("frameId").ToString() : "";
          if (v && !frame_ident.empty()) {
            View::ScriptContext& sc = v->contexts[context_id];
            sc.frame_ident = frame_ident;
            sc.name = name;
            sc.origin = context->GetString("origin").ToString();
            sc.is_default = aux->GetBool("isDefault");
          }
          if (v && aux && aux->GetBool("isDefault") && (!v->devtools_frames.count(frame_ident) || !v->new_frames.empty()))
            post_frame_hellos(v);
          if (v && aux && aux->GetBool("isDefault")) {
            auto known = v->devtools_frames.find(frame_ident);
            if (known != v->devtools_frames.end()) {
              give_frame_names(v, known->second, context_id);
              if (known->second) CefPostTask(TID_UI, base::BindOnce(&send_page_hello, view_, frame_ident));
            }
          }
          if (v && !frame_ident.empty()) {
            for (const auto& kv : v->frame_identifiers)
              if (kv.second == frame_ident) { frame_id = kv.first; break; }
            if (!frame_id) {
              auto fit = v->frame_ids.find(frame_ident);
              if (fit != v->frame_ids.end()) frame_id = fit->second;
            }
          }
          if (name.rfind("wv2-ext-", 0) == 0)
            CefPostTask(TID_UI, base::BindOnce(&extension_set_context_frame_id_ui, view_, context_id, frame_id));
        }
      }
    } else if (m == "Runtime.executionContextDestroyed") {
      CefRefPtr<CefValue> parsed = CefParseJSON(params_text, JSON_PARSER_RFC);
      View* v = view();
      if (v && parsed && parsed->GetType() == VTYPE_DICTIONARY)
        v->contexts.erase(parsed->GetDictionary()->GetInt("executionContextId"));
    } else if (m == "Runtime.executionContextsCleared") {
      // (those of iframes with a process of their own have numbers below 0)
      if (View* v = view()) v->contexts.erase(v->contexts.lower_bound(0), v->contexts.end());
    } else if (m == "Runtime.bindingCalled") {
      CefRefPtr<CefValue> parsed = CefParseJSON(params_text, JSON_PARSER_RFC);
      if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) return;
      CefRefPtr<CefDictionaryValue> p = parsed->GetDictionary();
      if (p->GetString("name") != "__wv2_binding") return;
      binding_called(p->GetString("payload").ToString(), p->GetInt("executionContextId"));
    } else if (m == "Runtime.exceptionThrown") {
      hlog("js_exception view=%u params=%.600s", view_, params_text.c_str());
    } else if (m == "Runtime.consoleAPICalled") {
      hlog("js_console view=%u params=%.400s", view_, params_text.c_str());
    }
  }

 private:
  void send_script_result(uint32_t req, bool success, const std::string& text) {
    // Runtime.evaluate: {result: RemoteObject, exceptionDetails?}; WebView2 returns the
    // value as JSON, "null" for undefined.
    CefRefPtr<CefValue> parsed = CefParseJSON(text, JSON_PARSER_RFC);
    if (!success || !parsed || parsed->GetType() != VTYPE_DICTIONARY) {
      send_msg(make_msg(WV2_SCRIPT_RESULT, view_, req, {"0", text}));
      return;
    }
    CefRefPtr<CefDictionaryValue> d = parsed->GetDictionary();
    if (d->HasKey("exceptionDetails")) {
      CefRefPtr<CefDictionaryValue> ex = d->GetDictionary("exceptionDetails");
      std::string text = ex ? ex->GetString("text").ToString() : "error";
      std::string name, description, details;
      int line = ex ? ex->GetInt("lineNumber") : 0;
      int column = ex ? ex->GetInt("columnNumber") : 0;
      if (ex) {
        CefRefPtr<CefDictionaryValue> exception = ex->GetDictionary("exception");
        if (exception) {
          name = exception->GetString("className").ToString();
          description = exception->GetString("description").ToString();
        }
        CefRefPtr<CefValue> container = CefValue::Create();
        container->SetDictionary(ex);
        details = CefWriteJSON(container, JSON_WRITER_DEFAULT).ToString();
      }
      if (name.empty()) name = "Error";
      if (!description.empty()) text = description;
      send_msg(make_msg(WV2_SCRIPT_RESULT, view_, req, {"0", text, name,
          std::to_string(line), std::to_string(column), details}));
      return;
    }
    CefRefPtr<CefDictionaryValue> r = d->GetDictionary("result");
    std::string json = "null", result_text;
    if (r && r->HasKey("value")) {
      if (!json_member_text(text, "result", &result_text) || !json_member_text(result_text, "value", &json))
        json = CefWriteJSON(r->GetValue("value"), JSON_WRITER_DEFAULT).ToString();
    }
    send_msg(make_msg(WV2_SCRIPT_RESULT, view_, req, {"1", json}));
  }

  // The frame and the extension a binding call comes from, from Chromium's record of the
  // script context that made it: the page can write anything in the payload itself.
  // An extension's content scripts run in a world of their own, "wv2-ext-<id>"; its pages
  // run in the main world of a frame at its own address.
  bool binding_source(View* v, int context_id, uint32_t* frame_id, std::string* ext_id, bool* main_world,
                      std::string* source) {
    if (!v) return false;
    auto cit = v->contexts.find(context_id);
    if (cit == v->contexts.end()) return false;
    const View::ScriptContext& c = cit->second;
    auto fit = v->devtools_frames.find(c.frame_ident);
    if (fit == v->devtools_frames.end()) return false;
    // a frame not known yet may be this iframe's, and the address known for it the last page's
    for (const auto& f : v->new_frames)
      if (fit->second && frame_may_be(v, f, fit->second)) return false;
    *frame_id = fit->second;
    CefRefPtr<CefFrame> frame = view_frame(v, fit->second);
    // The page that calls, which may be the last one, still running: its address is what the
    // application is told, and what an iframe's host objects are given by
    if (fit->second && c.is_default) {
      auto object = v->frame_objects.find(c.frame_key);
      auto id = v->frame_ids.find(c.frame_key);
      if (object == v->frame_objects.end() || id == v->frame_ids.end() || id->second != fit->second) return false;
      frame = object->second;
    }
    *source = !frame ? "" : fit->second ? unmap_file_url(frame->GetURL().ToString())
                                        : source_address(frame->GetURL().ToString());
    if (c.origin.rfind("http", 0) == 0 && origin_of(*source) != origin_of(c.origin)) {
      if (source->rfind("http", 0) == 0) *source = origin_of(c.origin);
    }
    *main_world = c.is_default;
    ext_id->clear();
    if (c.name.rfind("wv2-ext-", 0) == 0 && !c.is_default) {
      *ext_id = c.name.substr(8);
    } else if (c.is_default && frame) {
      std::string url = frame->GetURL().ToString();
      for (const char* scheme : {"wv2-extension://", "chrome-extension://"}) {
        size_t n = strlen(scheme);
        if (url.compare(0, n, scheme) == 0) *ext_id = url.substr(n, url.find('/', n) - n);
      }
    }
    return true;
  }

  // calls that came before their frame was known
  void place_calls(View* v) {
    std::deque<std::pair<std::string, int>> calls;
    calls.swap(v->unplaced_calls);
    for (auto& call : calls)
      if (v->contexts.count(call.second)) binding_called(call.first, call.second, true);
  }

  void binding_called(const std::string& payload, int context_id, bool again = false) {
    CefRefPtr<CefValue> parsed = CefParseJSON(payload, JSON_PARSER_RFC);
    if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) return;
    CefRefPtr<CefDictionaryValue> d = parsed->GetDictionary();
    std::string t = d->GetString("t").ToString();
    View* v = view();
    if (!v) return;
    if (t == "hello") {
      auto hit = v->hello_tokens.find(d->GetString("n").ToString());
      auto cit = v->contexts.find(context_id);
      if (hit == v->hello_tokens.end() || cit == v->contexts.end() || !cit->second.is_default) return;
      std::string ident = cit->second.frame_ident;
      uint32_t id = hit->second.first;
      std::string key = hit->second.second;
      v->hello_tokens.erase(hit);
      if (!key.empty()) {
        cit->second.frame_key = key;
        if (v->last_linked == key) v->last_linked.clear();
        auto f = new_frame(v, key);
        auto known = v->devtools_frames.find(ident);
        if (f == v->new_frames.end()) {
          auto have = v->frame_ids.find(key);
          if (have == v->frame_ids.end()) return;
          if (known == v->devtools_frames.end()) {
            if (frame_ident(v, have->second).empty()) {
              v->devtools_frames[ident] = have->second;
              give_frame_names(v, have->second, context_id);
            } else {
              f = frame_unlink(v, key);
              frame_register(v, f, ident);
            }
          } else if (known->second && known->second != have->second) {
            f = frame_unlink(v, key);
            frame_link(v, f, known->second, true);
          }
          place_calls(v);
          return;
        }
        if (known != v->devtools_frames.end() && known->second) frame_link(v, f, known->second, true);
        else if (known == v->devtools_frames.end()) frame_register(v, f, ident);
        return;
      }
      if (!v->devtools_frames.count(ident)) {
        v->devtools_frames[ident] = id;
        give_frame_names(v, id, context_id);
      }
      place_calls(v);
      return;
    }
    uint32_t frame_id = 0;
    std::string source_ext, source;
    bool main_world = false;
    bool waits = !again && std::any_of(v->unplaced_calls.begin(), v->unplaced_calls.end(),
                                       [&](const auto& call) { return call.second == context_id; });
    if (waits || !binding_source(v, context_id, &frame_id, &source_ext, &main_world, &source)) {
      if (v->contexts.count(context_id) && v->unplaced_calls.size() < 256) {
        v->unplaced_calls.emplace_back(payload, context_id);
        // its token may have come before the frame's script that returns it
        if (!again && !waits) post_frame_hellos(v);
      } else {
        hlog("binding_unknown_context view=%u context=%d t=%s", view_, context_id, t.c_str());
      }
      return;
    }
    if (t.rfind("ext_", 0) == 0) {
      // only an extension's own scripts speak for it
      if (source_ext.empty() || (d->HasKey("ext") && d->GetString("ext").ToString() != source_ext)) {
        hlog("binding_refused view=%u frame=%u t=%s", view_, frame_id, t.c_str());
        return;
      }
      d->SetString("ext", source_ext);
    } else if (!main_world) {
      return;  // the page's own messages come from its main world
    }
    if (t == "ext_send") {
      uint32_t fid = frame_id;
      extension_send_from_view(v, fid, d);
      return;
    }
    if (t == "ext_response") {
      extension_handle_response(d);
      return;
    }
    if (t == "ext_storage") {
      uint32_t fid = frame_id;
      extension_storage_request(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_tabs_query") {
      uint32_t fid = frame_id;
      extension_tabs_query(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_tabs_send") {
      uint32_t fid = frame_id;
      extension_tabs_send(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_connect") {
      uint32_t fid = frame_id;
      extension_handle_connect(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_port_post") {
      uint32_t fid = frame_id;
      extension_handle_port_post(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_port_disconnect") {
      uint32_t fid = frame_id;
      extension_handle_port_disconnect(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_port_ready") {
      uint32_t fid = frame_id;
      extension_handle_port_ready(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_tabs_op") {
      uint32_t fid = frame_id;
      extension_tabs_op(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_windows_op") {
      uint32_t fid = frame_id;
      extension_windows_op(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_runtime_op") {
      uint32_t fid = frame_id;
      extension_runtime_op(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_exec_script") {
      uint32_t fid = frame_id;
      extension_exec_script(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_dnr") {
      uint32_t fid = frame_id;
      extension_dnr_op(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_alarms") {
      uint32_t fid = frame_id;
      extension_alarms_op(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_notifications") {
      uint32_t fid = frame_id;
      extension_notifications_op(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_context_menus") {
      uint32_t fid = frame_id;
      extension_context_menus_op(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_permissions") {
      uint32_t fid = frame_id;
      extension_permissions_op(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_action") {
      uint32_t fid = frame_id;
      extension_action_op(false, "", view_, fid, d);
      return;
    }
    if (t == "ext_wr_block_decision") {
      extension_webrequest_block_decision(d);
      return;
    }
    if (t == "frameResult") {
      std::string token = d->GetString("token").ToString();
      auto eit = pending_ext_frame_evals.find(token);
      if (eit != pending_ext_frame_evals.end()) {
        ExtEvalTarget target = eit->second;
        if (target.eval_view != view_ || target.eval_frame != frame_id) return;
        pending_ext_frame_evals.erase(eit);
        if (d->GetInt("ok") != 0) {
          std::string value_json = "undefined";
          if (d->HasKey("value")) {
            CefRefPtr<CefValue> val = d->GetValue("value");
            if (val) value_json = CefWriteJSON(val, JSON_WRITER_DEFAULT).ToString();
          }
          extension_resolve_context(target.background, target.runtime_key, target.view, target.frame,
                                    target.req, true, value_json);
        } else {
          std::string err = d->GetString("error").ToString();
          extension_reject_context(target.background, target.runtime_key, target.view, target.frame,
                                   target.req, err.empty() ? "script error" : err);
        }
        return;
      }
      auto pit = pending_frame_results.find(token);
      if (pit == pending_frame_results.end()) return;
      if (pit->second.view != view_ || pit->second.frame != frame_id) return;
      uint32_t view_id = pit->second.view, req = pit->second.req;
      pending_frame_results.erase(pit);
      if (d->GetInt("ok") != 0) {
        std::string json = "null";
        if (d->HasKey("value") && !json_member_text(payload, "value", &json)) {
          CefRefPtr<CefValue> value = d->GetValue("value");
          if (value) json = CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString();
        }
        send_msg(make_msg(WV2_SCRIPT_RESULT, view_id, req, {"1", json}));
      } else {
        std::string error = d->GetString("error").ToString();
        send_msg(make_msg(WV2_SCRIPT_RESULT, view_id, req, {"0", error.empty() ? "error" : error}));
      }
      return;
    }
    if (t == "permIntent") {
      if (v) record_permission_intent(v, d->GetInt("kind"), frame_id);
      return;
    }
    if (t == "frameDom") {
      // Told of late by the page before: the one there now tells of itself, and if not, OnLoadEnd does
      auto context = v->contexts.find(context_id);
      auto shown = v->frame_identifiers.find(frame_id);
      if (context != v->contexts.end() && !context->second.frame_key.empty() && shown != v->frame_identifiers.end() &&
          context->second.frame_key != shown->second) {
        hlog("frame_dom_late view=%u frame=%u", view_, frame_id);
        return;
      }
      if (frame_id && v->frame_dom_sent.insert(frame_id).second)
        frame_dom_loaded(v, frame_id);
      return;
    }
    if (t == "notify" && v) {
      CefRefPtr<CefFrame> frame = view_frame(v, frame_id);
      std::string url = frame ? frame->GetURL().ToString() : "", origin = url;
      size_t scheme = url.find("://");
      if (scheme != std::string::npos) origin = url.substr(0, url.find_first_of("/?#", scheme + 3));
      std::string vibrate;
      CefRefPtr<CefListValue> vib = d->GetList("vibrate");
      for (size_t i = 0; vib && i < vib->GetSize(); i++) {
        double ms = vib->GetType(i) == VTYPE_INT ? vib->GetInt(i) : vib->GetDouble(i);
        vibrate += (i ? "," : "") + std::to_string(static_cast<long long>(ms > 0 ? ms : 0));
      }
      std::string id = d->GetString("id").ToString(), dir = d->GetString("dir").ToString();
      int silent = d->GetType("silent") == VTYPE_BOOL ? (d->GetBool("silent") ? 1 : 0) : -1;
      PageNotification& pn = v->notifications[id];
      pn.frame = frame_id;
      pn.title = d->GetString("title").ToString();
      pn.body = d->GetString("body").ToString();
      pn.icon = d->GetString("icon").ToString();
      pn.tag = d->GetString("tag").ToString();
      pn.origin = origin;
      pn.require_interaction = d->GetBool("requireInteraction");
      char ts[64];
      snprintf(ts, sizeof(ts), "%.3f",
               d->GetType("timestamp") == VTYPE_INT ? d->GetInt("timestamp") : d->GetDouble("timestamp"));
      send_msg(make_msg(WV2_NOTIFICATION, view_, 0,
          {id, origin, pn.title, pn.body, dir == "ltr" ? "1" : dir == "rtl" ? "2" : "0", d->GetString("lang").ToString(),
           pn.tag, pn.icon, d->GetString("badge").ToString(), d->GetString("image").ToString(),
           d->GetBool("renotify") ? "1" : "0", pn.require_interaction ? "1" : "0", std::to_string(silent), ts,
           vibrate, std::to_string(frame_id)}));
      return;
    }
    if (t == "worker" && v) {
      v->worker_intents.emplace_back(d->GetString("url").ToString(), frame_id);
      if (v->worker_intents.size() > 64) v->worker_intents.pop_front();
      return;
    }
    if (t == "notify_close" && v) {
      std::string id = d->GetString("id").ToString();
      auto it = v->notifications.find(id);
      if (it == v->notifications.end()) return;
      if (it->second.os_id) {
        page_notification_close(v, id, false);
      } else {
        send_msg(make_msg(WV2_NOTIFICATION_CLOSE, view_, 0, {id}));
      }
      return;
    }
    if (t == "msg") {
      send_msg(make_msg(WV2_WEB_MESSAGE, view_, 0,
          {source, d->HasKey("d") ? json_text_of(payload, "d", d->GetValue("d"))
                               : std::string("undefined"),  // postMessage(undefined), as Edge reports it
           std::to_string(frame_id)}));
      return;
    }
    if (t != "call") return;
    int id = d->GetInt("id");
    uint32_t view_id = view_;
    std::string args = CefWriteJSON(d->GetValue("a"), JSON_WRITER_DEFAULT).ToString();
    request_async(make_msg(WV2_HOST_OBJECT_CALL, view_, 0,
                           {d->GetString("o").ToString(), d->GetString("m").ToString(), args,
                            std::to_string(frame_id), source, "0"}),
                  [view_id, id, context_id](const Msg& reply) {
                    std::string js = "window.__wv2 && window.__wv2.resolve(" + std::to_string(id) + "," +
                                     (reply.num(0) ? "true," + (reply.str(1).empty() ? std::string("null") : reply.str(1))
                                                   : "false," + json_quote(reply.str(1))) + ")";
                    CefPostTask(TID_UI, base::BindOnce(&run_in_context, view_id, context_id, js));   // not in the next page
                  });
  }

  uint32_t view_;
  IMPLEMENT_REFCOUNTING(Client);
};

static void runtime_event(View* v, const std::string& method, CefRefPtr<CefDictionaryValue> params) {
  if (!v->client) return;
  CefRefPtr<CefValue> value = CefValue::Create();
  value->SetDictionary(params);
  v->client->devtools_event(method, CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString());
}

static uint32_t extension_create_hidden_tab_view(ExtensionRuntime* rt, uint32_t tab_id, int window_id,
                                                 bool active, const std::string& url) {
  if (!rt || !tab_id) return 0;
  if (views.count(tab_id)) return tab_id;
  Window parent = extension_ensure_hidden_parent();
  if (!parent) return 0;
  View* v = new View;
  v->id = tab_id;
  v->parent_xid = parent;
  v->hidden_extension_tab = true;
  v->extension_window_id = window_id > 0 ? window_id : 1;
  v->extension_tab_active = active;
  v->profile_name = rt->profile_name;
  v->in_private = rt->in_private;
  v->request_context = rt->request_context;
  v->context_menus = false;
  v->accelerator_keys = false;
  v->created_sent = true;
  v->hidden_initial_url = url.empty() ? "about:blank" : url;
  v->hidden_navigate_pending = true;
  {
    uint32_t source_id = extension_first_primary_view_id(rt);
    auto sit = views.find(source_id);
    if (sit != views.end() && sit->second) {
      View* src = sit->second;
      std::lock_guard<std::mutex> vlock(virtual_hosts_lock);
      v->virtual_hosts = src->virtual_hosts;
      v->script_locale = src->script_locale;
    }
  }
  v->extensions[rt->id] = {rt->id, rt->path, true, {}};
  rt->views.insert(tab_id);
  rt->enabled_views.insert(tab_id);
  std::string profile_key = extension_runtime_profile_key(rt->key);
  for (auto& kv : extension_runtimes) {
    ExtensionRuntime* other = kv.second.get();
    if (!other || other == rt) continue;
    if (extension_runtime_profile_key(kv.first) != profile_key) continue;
    if (other->views.empty()) continue;
    v->extensions[other->id] = {other->id, other->path, true, {}};
    other->views.insert(tab_id);
    other->enabled_views.insert(tab_id);
  }
  views[tab_id] = v;
  set_hidden_extension_view_id(tab_id, true);
  CefWindowInfo info;
  info.SetAsChild(parent, CefRect(0, 0, 1, 1));
  CefBrowserSettings settings;
  v->client = new Client(tab_id);
  hlog("hidden_tab_create id=%u window=%d url=%s", tab_id, v->extension_window_id,
       v->hidden_initial_url.c_str());
  CefBrowserHost::CreateBrowser(info, v->client, "about:blank", settings, nullptr, rt->request_context);
  return tab_id;
}

static void extension_close_hidden_tab_view(uint32_t tab_id) {
  auto it = views.find(tab_id);
  if (it == views.end() || !it->second) return;
  View* v = it->second;
  if (!v->hidden_extension_tab) return;
  v->hidden_close_requested = true;
  v->hidden_navigate_pending = false;
  if (v->browser) v->browser->GetHost()->CloseBrowser(true);
  hlog("hidden_tab_close id=%u browser=%d", tab_id, v->browser ? 1 : 0);
}

static bool action_ui_open_popup_ui(ExtensionRuntime* rt, const std::string& url,
                                    int anchor_x, int anchor_y, int anchor_w, int anchor_h,
                                    bool has_anchor) {
  if (!rt || !watch_display) return false;
  uint32_t id = next_extension_virtual_tab++;
  const int popup_w = to_pixels(360), popup_h = to_pixels(260);
  int screen_w = DisplayWidth(watch_display, DefaultScreen(watch_display));
  int screen_h = DisplayHeight(watch_display, DefaultScreen(watch_display));
  int px = 140, py = 170;
  if (has_anchor) {
    px = anchor_x + anchor_w / 2 - popup_w / 2;
    if (px < 0) px = 0;
    if (px + popup_w > screen_w) px = std::max(0, screen_w - popup_w);
    py = anchor_y + anchor_h + 4;
    if (py + popup_h > screen_h) py = anchor_y - popup_h - 4;
    if (py < 0) py = 0;
    if (py + popup_h > screen_h) py = std::max(0, screen_h - popup_h);
  }
  unsigned long xid = XCreateSimpleWindow(
      watch_display, DefaultRootWindow(watch_display),
      px, py, popup_w, popup_h, 1,
      BlackPixel(watch_display, DefaultScreen(watch_display)),
      WhitePixel(watch_display, DefaultScreen(watch_display)));
  if (!xid) return false;
  XStoreName(watch_display, xid, "WV2 Action Popup");
  // Make the popup override-redirect so the window manager does not relocate
  // it away from the action button; the requested anchor coordinates are final.
  XSetWindowAttributes popup_attrs;
  memset(&popup_attrs, 0, sizeof(popup_attrs));
  popup_attrs.override_redirect = True;
  XChangeWindowAttributes(watch_display, xid, CWOverrideRedirect, &popup_attrs);
  XSelectInput(watch_display, xid, StructureNotifyMask);
  XMapWindow(watch_display, xid);
  XFlush(watch_display);
  View* v = new View;
  v->id = id;
  v->parent_xid = xid;
  v->hidden_extension_tab = true;
  v->action_popup_view = true;
  v->action_popup_ext_key = rt->key;
  v->action_popup_xid = xid;
  v->profile_name = rt->profile_name;
  v->in_private = rt->in_private;
  v->request_context = rt->request_context;
  v->context_menus = false;
  v->accelerator_keys = false;
  v->created_sent = true;
  v->hidden_initial_url = url;
  v->hidden_navigate_pending = true;
  uint32_t source_id = extension_first_primary_view_id(rt);
  auto sit = views.find(source_id);
  if (sit != views.end() && sit->second) {
    View* src = sit->second;
    std::lock_guard<std::mutex> vlock(virtual_hosts_lock);
    v->virtual_hosts = src->virtual_hosts;
    v->script_locale = src->script_locale;
  }
  v->extensions[rt->id] = {rt->id, rt->path, true, {}};
  rt->views.insert(id);
  rt->enabled_views.insert(id);
  views[id] = v;
  set_hidden_extension_view_id(id, true);
  CefWindowInfo info;
  info.SetAsChild(xid, CefRect(0, 0, 360, 260));   // in units
  CefBrowserSettings settings;
  settings.background_color = 0xffffffff;
  v->client = new Client(id);
  hlog("action_popup_open view=%u xid=%lu ext=%s url=%s x=%d y=%d w=%d h=%d anchor_x=%d anchor_y=%d anchor_w=%d anchor_h=%d screen_w=%d screen_h=%d",
       id, xid, rt->id.c_str(), url.c_str(), px, py, popup_w, popup_h,
       anchor_x, anchor_y, anchor_w, anchor_h, screen_w, screen_h);
  CefBrowserHost::CreateBrowser(info, v->client, "about:blank", settings, nullptr, rt->request_context);
  return true;
}

static void action_ui_click_on_ui(uint32_t view_id, std::string ext_id,
                                  int anchor_x, int anchor_y, int anchor_w, int anchor_h,
                                  bool has_anchor) {
  auto vit = views.find(view_id);
  if (vit == views.end() || !vit->second) return;
  View* v = vit->second;
  auto rit = extension_runtimes.find(extension_runtime_key(v, ext_id));
  if (rit == extension_runtimes.end()) return;
  ExtensionRuntime* rt = rit->second.get();
  if (!rt->has_action || !extension_action_effective_enabled(rt, view_id)) return;
  if (extension_has_permission(rt, "activeTab")) {
    uint32_t active_id = extension_first_primary_view_id(rt);
    auto av = views.find(active_id);
    if (av != views.end() && av->second && av->second->browser && av->second->browser->GetMainFrame()) {
      View* tv = av->second;
      std::string url = unmap_file_url(tv->browser->GetMainFrame()->GetURL().ToString());
      rt->active_tab_grants[tv->id] = url;
      hlog("active_tab_granted view=%u ext=%s url=%s reason=action", tv->id, rt->id.c_str(), url.c_str());
    }
  }
  bool had_popup = false;
  for (const auto& kv : views) {
    View* pv = kv.second;
    if (pv && pv->action_popup_view && pv->action_popup_ext_key == rt->key) {
      had_popup = true;
      if (pv->browser) pv->browser->GetHost()->CloseBrowser(true);
    }
  }
  if (had_popup) {
    hlog("action_clicked view=%u ext=%s popup=closed", view_id, ext_id.c_str());
    return;
  }
  std::string popup = extension_action_effective_popup(rt, view_id);
  if (!popup.empty()) {
    std::string url = popup;
    if (url.rfind("chrome-extension://", 0) != 0 && url.rfind("wv2-extension://", 0) != 0 &&
        url.find("://") == std::string::npos) {
      while (!url.empty() && url[0] == '/') url.erase(0, 1);
      url = "chrome-extension://" + rt->id + "/" + url;
    }
    action_ui_open_popup_ui(rt, url, anchor_x, anchor_y, anchor_w, anchor_h, has_anchor);
    hlog("action_clicked view=%u ext=%s popup=%s", view_id, ext_id.c_str(), popup.c_str());
    return;
  }
  uint32_t active_id = extension_first_primary_view_id(rt);
  std::string tab_json = "null";
  auto av = views.find(active_id);
  if (av != views.end() && av->second) {
    int index = 0;
    bool active = true;
    tab_json = extension_tab_json(rt, av->second, index, active);
  }
  std::string js = "window.__wv2_ext_action_clicked && window.__wv2_ext_action_clicked(" +
                   json_quote(rt->id) + "," + json_quote(tab_json) + ");";
  extension_notification_broadcast_js(rt, js);
  hlog("action_clicked view=%u ext=%s popup=", view_id, ext_id.c_str());
}

// ---------------------------------------------------------------------------
// Following the size of the X windows Wine gives the WebViews

static std::mutex parents_lock;
static std::map<unsigned long, uint32_t> parents;  // parent xid -> view

static void resize_view(uint32_t view_id, int w, int h) {
  auto it = views.find(view_id);
  if (it == views.end() || !it->second->browser) return;
  Display* d = cef_get_xdisplay();
  ::Window win = it->second->browser->GetHost()->GetWindowHandle();
  XResizeWindow(d, win, w, h);
  XFlush(d);
}

// Chromium's X window has an alpha channel, unlike the one it is in: the X server keeps it apart
// and copies it into that one when Chromium draws. What an application paints over it, like a
// window around it that it paints late after a restore, stays on top of a page that does not
// change. The server tells what is drawn in both: when the outer one changes where Chromium did
// not draw at that time, have the server copy the page again. Something painted right after
// Chromium drew looks like the server's own copy, so what was drawn is copied once more later.
// Without a GPU Chromium has no window of its own and draws in the browser's: anything drawn there
// may be over the page, so once it is still, Chromium is asked to draw it again. It is asked with a
// GPU too when the page is on the screen again and after something was painted over it: what
// Chromium drew before the server had made its window anew is lost, and the copies are black then.
struct PageWindow {
  uint32_t view = 0;
  std::map<::Window, Damage> inner;                      // Chromium's
  std::deque<std::pair<Time, XRectangle>> drawn;         // in those, lately
  std::vector<XRectangle> own;                           // copies asked for here, not reported yet
  std::chrono::steady_clock::time_point own_at;
  int left = 0, top = 0, right = 0, bottom = 0;          // to copy once more
  bool settling = false;
  bool asked = false;                                    // Chromium, to draw again
  bool draw_again = false;                               // to ask it once the page is still
  Time answered = 0;
  std::chrono::steady_clock::time_point changed, since, covered, asked_at;
};
static std::mutex page_windows_lock;
static std::map<::Window, PageWindow> page_windows;      // by the browser's window

static bool rect_inside(const XRectangle& a, const XRectangle& b) {
  return b.x <= a.x && b.y <= a.y && b.x + b.width >= a.x + a.width && b.y + b.height >= a.y + a.height;
}

static void page_draw_again(::Window win, PageWindow& p) {
  ::Window root;
  int x, y;
  unsigned int w, h, border, depth;
  if (!XGetGeometry(watch_display, win, &root, &x, &y, &w, &h, &border, &depth)) return;
  XEvent ev = {};
  ev.xexpose.type = Expose;
  ev.xexpose.window = win;
  ev.xexpose.width = w;
  ev.xexpose.height = h;
  XSendEvent(watch_display, win, False, ExposureMask, &ev);
  XFlush(watch_display);
  p.asked = true;
  p.asked_at = std::chrono::steady_clock::now();
}

static void page_copy(::Window win, PageWindow& p, int left, int top, int right, int bottom) {
  p.own.clear();
  if (p.inner.empty()) return page_draw_again(win, p);
  for (const auto& kv : p.inner) {
    ::Window root;
    int x, y;
    unsigned int w, h, border, depth;
    if (!XGetGeometry(watch_display, kv.first, &root, &x, &y, &w, &h, &border, &depth)) continue;
    int r = std::min(right, (int)w), b = std::min(bottom, (int)h);   // (a larger one has no effect)
    if (r <= left || b <= top) continue;
    XRectangle area = {(short)left, (short)top, (unsigned short)(r - left), (unsigned short)(b - top)};
    XserverRegion region = XFixesCreateRegion(watch_display, &area, 1);
    XDamageAdd(watch_display, kv.first, region);
    XFixesDestroyRegion(watch_display, region);
    p.own.push_back(area);
  }
  p.own_at = std::chrono::steady_clock::now();
  XFlush(watch_display);
}

static void page_uncover(::Window win) {
  std::lock_guard<std::mutex> lock(page_windows_lock);
  auto it = page_windows.find(win);
  if (it != page_windows.end()) page_copy(win, it->second, 0, 0, 32767, 32767);
}

static void page_settle(::Window win) {
  std::lock_guard<std::mutex> lock(page_windows_lock);
  auto it = page_windows.find(win);
  if (it == page_windows.end()) return;
  PageWindow& p = it->second;
  auto now = std::chrono::steady_clock::now();
  // a page that moves all the time is not waited for
  if (now - p.changed < std::chrono::milliseconds(290) && now - p.since < std::chrono::seconds(1)) {
    CefPostDelayedTask(TID_UI, base::BindOnce(&page_settle, win), 100);
    return;
  }
  p.settling = false;
  hlog("page_settle view=%u", p.view);
  page_copy(win, p, p.left, p.top, p.right, p.bottom);
  if (p.draw_again && !p.inner.empty()) page_draw_again(win, p);
  p.draw_again = false;
}

static void page_changed(::Window win, PageWindow& p, int left, int top, int right, int bottom) {
  p.changed = std::chrono::steady_clock::now();
  if (p.settling) {
    p.left = std::min(p.left, left); p.top = std::min(p.top, top);
    p.right = std::max(p.right, right); p.bottom = std::max(p.bottom, bottom);
    return;
  }
  p.left = left; p.top = top; p.right = right; p.bottom = bottom;
  p.since = p.changed;
  p.settling = true;
  CefPostDelayedTask(TID_UI, base::BindOnce(&page_settle, win), 300);
}

static void page_window_inner(PageWindow& p, ::Window inner) {
  if (!p.inner.count(inner)) p.inner[inner] = XDamageCreate(watch_display, inner, XDamageReportRawRectangles);
}

// libXi is loaded here, as in Wine, so that the host starts without it
static decltype(&XISelectEvents) xi_select = nullptr;

static void clicks_init() {
  int opcode, event, error, major = 2, minor = 0;
  void* lib = dlopen("libXi.so.6", RTLD_NOW);
  auto version = lib ? reinterpret_cast<decltype(&XIQueryVersion)>(dlsym(lib, "XIQueryVersion")) : nullptr;
  if (lib) xi_select = reinterpret_cast<decltype(&XISelectEvents)>(dlsym(lib, "XISelectEvents"));
  if (version && xi_select && XQueryExtension(watch_display, "XInputExtension", &opcode, &event, &error) &&
      version(watch_display, &major, &minor) == Success)
    xi_opcode = opcode;
  else
    fprintf(stderr, "wv2host: no XInput 2: pages can take the focus without a click\n");
}

static bool window_inside(Display* d, ::Window win, ::Window outer);

// While the application's window around it has the keyboard, Chromium believes to have the focus as
// soon as the mouse pointer is in its window. The X server takes that back when the window gets the
// keyboard with a click: the page lost the focus for a moment, and a drop-down list that the click
// opened was closed. So it is taken back at once.
static void page_no_pointer_focus(::Window win) {
  XEvent ev = {};
  ev.xfocus.type = FocusOut;
  ev.xfocus.window = win;
  ev.xfocus.mode = NotifyNormal;
  ev.xfocus.detail = NotifyPointer;
  XSendEvent(watch_display, win, False, FocusChangeMask, &ev);
  XFlush(watch_display);
}

// Which input of a page's window comes here as well as to Chromium: clicks, and the keys while the page
// does not have the keyboard. X gives the keys of the application's window to the page's when the pointer
// is in that, and Chromium drops them.
static void page_input_select(::Window win, bool keys) {
  if (!xi_opcode) return;
  unsigned char bits[XIMaskLen(XI_LASTEVENT)] = {};
  XIEventMask mask = {XIAllMasterDevices, sizeof(bits), bits};
  XISetMask(bits, XI_ButtonPress);
  if (keys) {
    XISetMask(bits, XI_KeyPress);
    XISetMask(bits, XI_KeyRelease);
  }
  xi_select(watch_display, win, &mask, 1);
}

// Gives such a key to the window that has the keyboard, if the page's is in that
static void page_key_pass_on(const XIDeviceEvent& key) {
  ::Window focus = 0, child;
  int revert;
  XGetInputFocus(watch_display, &focus, &revert);
  // (not to the page's own, should it have the keyboard meanwhile: Chromium has had the key)
  if (focus <= PointerRoot || focus == key.event || !window_inside(watch_display, key.event, focus)) return;
  XEvent ev = {};
  ev.xkey.type = key.evtype == XI_KeyPress ? KeyPress : KeyRelease;
  ev.xkey.window = focus;
  ev.xkey.root = key.root;
  ev.xkey.time = key.time;
  ev.xkey.x_root = static_cast<int>(key.root_x);
  ev.xkey.y_root = static_cast<int>(key.root_y);
  XTranslateCoordinates(watch_display, key.root, focus, ev.xkey.x_root, ev.xkey.y_root, &ev.xkey.x, &ev.xkey.y, &child);
  ev.xkey.state = (key.mods.effective & 0xff) | (key.group.effective & 3) << 13;
  ev.xkey.keycode = key.detail;
  ev.xkey.same_screen = True;
  XSendEvent(watch_display, focus, False, ev.xkey.type == KeyPress ? KeyPressMask : KeyReleaseMask, &ev);
  XFlush(watch_display);
}

static void page_window_watch(uint32_t view, ::Window win) {
  if (!watch_display || !damage_event || !win) return;
  std::lock_guard<std::mutex> lock(page_windows_lock);
  PageWindow& p = page_windows[win];
  p.view = view;
  XSelectInput(watch_display, win, SubstructureNotifyMask | StructureNotifyMask | FocusChangeMask | EnterWindowMask | VisibilityChangeMask);
  page_no_pointer_focus(win);   // the pointer may be in it already
  ::Window focus = 0;
  int revert;
  XGetInputFocus(watch_display, &focus, &revert);
  page_input_select(win, focus != win);
  XDamageCreate(watch_display, win, XDamageReportRawRectangles);
  ::Window root, parent, *children = nullptr;
  unsigned int count = 0;
  if (XQueryTree(watch_display, win, &root, &parent, &children, &count))
    for (unsigned int i = 0; i < count; i++) page_window_inner(p, children[i]);
  if (children) XFree(children);
  XFlush(watch_display);
}

// A click in a page gives its WebView the focus. X sends it here only when the page gets it too: not
// when something is above the page, or while a menu somewhere has grabbed the mouse.
static bool page_clicked(XEvent& ev) {
  if (!xi_opcode || ev.type != GenericEvent || ev.xcookie.extension != xi_opcode) return false;
  if (!XGetEventData(watch_display, &ev.xcookie)) return true;
  uint32_t view = 0;
  if (ev.xcookie.evtype == XI_ButtonPress) {
    const XIDeviceEvent& click = *static_cast<XIDeviceEvent*>(ev.xcookie.data);
    std::lock_guard<std::mutex> lock(page_windows_lock);
    auto it = page_windows.find(click.event);
    if (it != page_windows.end() && (click.detail < 4 || click.detail > 7)) view = it->second.view;  // 4 to 7: the wheel
  } else if (ev.xcookie.evtype == XI_KeyPress || ev.xcookie.evtype == XI_KeyRelease) {
    page_key_pass_on(*static_cast<XIDeviceEvent*>(ev.xcookie.data));
  }
  XFreeEventData(watch_display, &ev.xcookie);
  if (view) {
    hlog("click view=%u", view);
    send_msg(make_msg(WV2_GOT_FOCUS, view, 0, {"0"}));
  }
  return true;
}

// TRUE when the event was about one of these windows only
static bool page_window_event(const XEvent& ev) {
  std::unique_lock<std::mutex> lock(page_windows_lock);
  if (ev.type == EnterNotify && page_windows.count(ev.xcrossing.window)) {
    if (ev.xcrossing.focus && ev.xcrossing.detail != NotifyInferior) page_no_pointer_focus(ev.xcrossing.window);
    return true;
  }
  if (ev.type == FocusIn && ev.xfocus.detail == NotifyPointer && page_windows.count(ev.xfocus.window)) {
    page_no_pointer_focus(ev.xfocus.window);
    return true;
  }
  // the keyboard went to a window around it: Chromium takes that for the pointer's focus by itself
  if (ev.type == FocusOut && (ev.xfocus.detail == NotifyAncestor || ev.xfocus.detail == NotifyVirtual) &&
      ev.xfocus.mode != NotifyGrab && ev.xfocus.mode != NotifyUngrab && page_windows.count(ev.xfocus.window))
    page_no_pointer_focus(ev.xfocus.window);
  if (ev.type == FocusIn || ev.type == FocusOut) {
    if ((ev.xfocus.detail == NotifyAncestor || ev.xfocus.detail == NotifyInferior || ev.xfocus.detail == NotifyNonlinear) &&
        ev.xfocus.mode != NotifyGrab &&
        ev.xfocus.mode != NotifyUngrab && page_windows.count(ev.xfocus.window)) {
      page_input_select(ev.xfocus.window, ev.type == FocusOut);
      XFlush(watch_display);
    }
    // Wine gives the keyboard to the application's window when the window manager activates that,
    // also after a WebView in it had got it. The loader knows whether the WebView should have it.
    auto it = page_windows.find(ev.xfocus.window);
    if (ev.type == FocusOut && ev.xfocus.detail == NotifyAncestor && ev.xfocus.mode != NotifyGrab &&
        ev.xfocus.mode != NotifyUngrab && it != page_windows.end()) {
      uint32_t view = it->second.view;
      lock.unlock();
      hlog("keyboard_gone view=%u", view);
      send_msg(make_msg(WV2_KEYBOARD_GONE, view, 0));
    } else if (ev.type == FocusIn && ev.xfocus.detail <= NotifyNonlinear && ev.xfocus.mode != NotifyGrab &&
               ev.xfocus.mode != NotifyUngrab && it != page_windows.end() && xi_opcode) {
      // the loader looks whether it should
      uint32_t view = it->second.view;
      lock.unlock();
      send_msg(make_msg(WV2_GOT_FOCUS, view, 0, {"1"}));
    }
    return true;
  }
  if (ev.type == VisibilityNotify) {
    // also when its window is restored; it is not told when it goes
    auto it = page_windows.find(ev.xvisibility.window);
    if (it == page_windows.end()) return false;
    if (ev.xvisibility.state == VisibilityFullyObscured) return true;
    hlog("page_visible view=%u", it->second.view);
    page_changed(it->first, it->second, 0, 0, 32767, 32767);
    it->second.draw_again = true;
    return true;
  }
  if (ev.type == CreateNotify) {
    auto it = page_windows.find(ev.xcreatewindow.parent);
    if (it != page_windows.end()) page_window_inner(it->second, ev.xcreatewindow.window);
    XFlush(watch_display);
    return true;
  }
  if (ev.type == DestroyNotify) {
    page_windows.erase(ev.xdestroywindow.window);        // its damage objects went with it
    auto it = page_windows.find(ev.xdestroywindow.event);
    if (it != page_windows.end()) it->second.inner.erase(ev.xdestroywindow.window);
    return false;
  }
  if (!damage_event || ev.type != damage_event + XDamageNotify) return false;
  const XDamageNotifyEvent& d = reinterpret_cast<const XDamageNotifyEvent&>(ev);
  auto it = page_windows.find(d.drawable);
  if (it == page_windows.end()) {
    for (auto& kv : page_windows) {
      if (!kv.second.inner.count(d.drawable)) continue;
      PageWindow& p = kv.second;
      p.drawn.emplace_back(d.timestamp, d.area);
      if (p.drawn.size() > 32) p.drawn.pop_front();
      // (a window that is not shown reports none)
      if (std::chrono::steady_clock::now() - p.own_at > std::chrono::milliseconds(100)) p.own.clear();
      auto own = std::find_if(p.own.begin(), p.own.end(), [&](const XRectangle& o) {
        return rect_inside(o, d.area) && rect_inside(d.area, o);
      });
      if (own != p.own.end()) p.own.erase(own);
      else page_changed(kv.first, p, d.area.x, d.area.y, d.area.x + d.area.width, d.area.y + d.area.height);
    }
    return true;
  }
  PageWindow& p = it->second;
  if (p.inner.empty()) {
    // its answer, in one part for each that is visible
    if (p.asked && std::chrono::steady_clock::now() - p.asked_at < std::chrono::seconds(1)) p.answered = d.timestamp;
    p.asked = false;
    if (d.timestamp - p.answered <= 15) return true;
    page_changed(d.drawable, p, 0, 0, 32767, 32767);
    return true;
  }
  for (const auto& r : p.drawn)
    if (d.timestamp - r.first <= 20 && rect_inside(d.area, r.second)) return true;   // the server's copy, made at once
  page_changed(d.drawable, p, 0, 0, 32767, 32767);
  p.draw_again = true;
  auto now = std::chrono::steady_clock::now();
  if (now - p.covered < std::chrono::milliseconds(200)) return true;   // page_settle does it
  p.covered = now;
  hlog("page_covered view=%u area=%d,%d %dx%d", p.view, d.area.x, d.area.y, d.area.width, d.area.height);
  CefPostDelayedTask(TID_UI, base::BindOnce(&page_uncover, d.drawable), 10);
  return true;
}

// IsStatusBarEnabled: Chromium's status bar is a small window of its own at the lower left of the
// page, which CEF can only turn off when it creates the browser. While a WebView's is off, it is
// taken off the screen as soon as it is shown.
static std::set<::Window> status_bar_off;    // the windows of these WebViews; parents_lock

// Whether a window is in another one, at any depth
static bool window_inside(Display* d, ::Window win, ::Window outer) {
  while (win) {
    ::Window root, parent, *children = nullptr;
    unsigned int count;
    if (!XQueryTree(d, win, &root, &parent, &children, &count)) return false;
    if (children) XFree(children);
    if (!parent || parent == root) return false;
    if (parent == outer) return true;
    win = parent;
  }
  return false;
}

// Gives the page the keyboard from the application's window around it, and only from that.
// Chromium does not ask for it when it believes to have it: it has not noticed yet that it lost
// it, or was given it while its window was not on the screen, which the X server refuses.
static void page_take_keyboard(::Window page) {
  Display* d = cef_get_xdisplay();
  ::Window focus = 0;
  int revert;
  XWindowAttributes a;
  XGetInputFocus(d, &focus, &revert);
  if (!page || focus <= PointerRoot || !XGetWindowAttributes(d, page, &a) || a.map_state != IsViewable ||
      !window_inside(d, page, focus))
    return;
  hlog("keyboard_take page=%lx from=%lx", page, focus);
  XSetInputFocus(d, page, RevertToParent, CurrentTime);
  XFlush(d);
}

// Something else of the application has the focus: its window gets the keyboard back from the page,
// or with none given the one that is active for the window manager
static void page_leave_keyboard(::Window page, ::Window window) {
  Display* d = cef_get_xdisplay();
  ::Window focus = 0;
  int revert;
  XWindowAttributes a;
  XGetInputFocus(d, &focus, &revert);
  if (!page || focus <= PointerRoot || (focus != page && !window_inside(d, focus, page))) return;
  if (!window) {
    Atom type;
    int format;
    unsigned long count = 0, left;
    unsigned char* data = nullptr;
    if (XGetWindowProperty(d, DefaultRootWindow(d), XInternAtom(d, "_NET_ACTIVE_WINDOW", False), 0, 1, False, XA_WINDOW,
                           &type, &format, &count, &left, &data) == Success && data && count && format == 32)
      window = *reinterpret_cast<unsigned long*>(data);
    if (data) XFree(data);
  }
  if (!window || !XGetWindowAttributes(d, window, &a) || a.map_state != IsViewable) return;
  hlog("keyboard_leave page=%lx to=%lx", page, window);
  XSetInputFocus(d, window, RevertToParent, CurrentTime);
  XFlush(d);
}

// Where the keyboard is, for the log
static void focus_log(View* v, const char* when) {
  if (!getenv("WV2HOST_LOG")) return;
  ::Window focus = 0, page = v->browser ? v->browser->GetHost()->GetWindowHandle() : 0;
  int revert;
  XWindowAttributes a = {};
  Display* d = cef_get_xdisplay();
  XGetInputFocus(d, &focus, &revert);
  if (page) XGetWindowAttributes(d, page, &a);
  hlog("focus_%s view=%u focus=%lx page=%lx parent=%lx viewable=%d", when, v->id, focus, page, v->parent_xid, a.map_state == IsViewable);
}

static void status_bar_set(::Window parent, bool on) {
  std::lock_guard<std::mutex> lock(parents_lock);
  if (on) status_bar_off.erase(parent);
  else status_bar_off.insert(parent);
  XSelectInput(watch_display, DefaultRootWindow(watch_display), status_bar_off.empty() ? 0 : SubstructureNotifyMask);
  XFlush(watch_display);
}

static std::vector<unsigned char> window_property(::Window win, const char* name, Atom type) {
  Atom actual;
  int format;
  unsigned long count = 0, left;
  unsigned char* data = nullptr;
  std::vector<unsigned char> out;
  if (XGetWindowProperty(watch_display, win, XInternAtom(watch_display, name, False), 0, 64, False, type, &actual,
                         &format, &count, &left, &data) == Success && data && actual == type)
    out.assign(data, data + count * (format == 32 ? sizeof(long) : format / 8));
  if (data) XFree(data);
  return out;
}

static void status_bar_shown(const XMapEvent& ev) {
  if (!ev.override_redirect) return;
  std::vector<unsigned char> pid = window_property(ev.window, "_NET_WM_PID", XA_CARDINAL),
                             type = window_property(ev.window, "_NET_WM_WINDOW_TYPE", XA_ATOM);
  if (pid.size() < sizeof(long) || type.size() < sizeof(long)) return;
  if (*reinterpret_cast<long*>(pid.data()) != getpid() ||
      *reinterpret_cast<Atom*>(type.data()) != XInternAtom(watch_display, "_NET_WM_WINDOW_TYPE_NOTIFICATION", False))
    return;
  ::Window root = DefaultRootWindow(watch_display), child;
  XWindowAttributes bar, page;
  if (!XGetWindowAttributes(watch_display, ev.window, &bar)) return;
  std::lock_guard<std::mutex> lock(parents_lock);
  for (::Window parent : status_bar_off) {
    int x, y;
    if (!XGetWindowAttributes(watch_display, parent, &page) ||
        !XTranslateCoordinates(watch_display, parent, root, 0, 0, &x, &y, &child))
      continue;
    // One line high, in a lower corner. It moves down out of the way of the pointer. (Lists of a
    // page's fields are such windows too, but are where their field is.)
    const int near = to_pixels(8);
    bool corner = std::abs(bar.x - x) <= near || std::abs(bar.x + bar.width - (x + page.width)) <= near;
    int below = bar.y + bar.height - (y + page.height);
    if (!corner || bar.height > to_pixels(64) || below < -near || below > bar.height + near) continue;
    hlog("status_bar_hidden window=%lx", ev.window);
    XUnmapWindow(watch_display, ev.window);
    XFlush(watch_display);
    return;
  }
}

static void watch_parents() {
  for (;;) {
    XEvent ev;
    XNextEvent(watch_display, &ev);
    if (ev.xany.window == DefaultRootWindow(watch_display) &&
        (ev.type == MapNotify || ev.type == UnmapNotify || ev.type == ConfigureNotify || ev.type == CreateNotify ||
         ev.type == DestroyNotify || ev.type == ReparentNotify || ev.type == GravityNotify || ev.type == CirculateNotify)) {
      if (ev.type == MapNotify) status_bar_shown(ev.xmap);
      continue;
    }
    if (page_clicked(ev)) continue;
    if (page_window_event(ev)) continue;
    if (ev.type == Expose) {
      bool is_menu = false;
      {
        std::lock_guard<std::mutex> lock(context_menu_ui_lock);
        is_menu = context_menu_windows.count(ev.xexpose.window) > 0;
      }
      if (is_menu) {
        context_menu_overlay_draw(ev.xexpose.window);
        continue;
      }
      bool is_action = false;
      {
        std::lock_guard<std::mutex> lock(action_ui_lock);
        is_action = action_bars.count(ev.xexpose.window) > 0;
      }
      if (is_action) action_bar_draw(ev.xexpose.window);
      continue;
    }
    if (ev.type == MotionNotify) {
      std::shared_ptr<ContextMenuOverlayWindow> menu_win;
      {
        std::lock_guard<std::mutex> lock(context_menu_ui_lock);
        auto it = context_menu_windows.find(ev.xmotion.window);
        if (it != context_menu_windows.end()) menu_win = it->second;
      }
      if (menu_win) {
        const int y = ui_units(ev.xmotion.y);
        int hover = -1;
        for (size_t i = 0; i < menu_win->rows.size(); i++) {
          const auto& row = menu_win->rows[i];
          if (row.kind != 3 && y >= row.y && y < row.y + row.h) {
            hover = static_cast<int>(i);
            break;
          }
        }
        if (hover != menu_win->hover) {
          menu_win->hover = hover;
          context_menu_overlay_draw(menu_win->xid);
        }
        continue;
      }
    }
    if (ev.type == KeyPress) {
      if (ev.xkey.keycode == XKeysymToKeycode(watch_display, XK_Escape)) {
        context_menu_overlay_close_all();
        continue;
      }
    }
    if (ev.type == ButtonPress) {
      std::shared_ptr<ContextMenuOverlayWindow> menu_win;
      {
        std::lock_guard<std::mutex> lock(context_menu_ui_lock);
        auto it = context_menu_windows.find(ev.xbutton.window);
        if (it != context_menu_windows.end()) menu_win = it->second;
      }
      if (menu_win) {
        context_menu_overlay_handle_press(menu_win, ev.xbutton.x, ev.xbutton.y, ev.xbutton.button);
        continue;
      }
      uint32_t view_id = 0;
      std::string ext_id;
      int button_x = 0, button_y = 0, button_w = 0, button_h = 0;
      {
        std::lock_guard<std::mutex> lock(action_ui_lock);
        auto it = action_bars.find(ev.xbutton.window);
        if (it != action_bars.end()) {
          const int x = ui_units(ev.xbutton.x), y = ui_units(ev.xbutton.y);
          for (const auto& b : it->second.buttons) {
            if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h) {
              view_id = it->second.view_id;
              ext_id = b.ext_id;
              button_x = ui_pixels(b.x);
              button_y = ui_pixels(b.y);
              button_w = ui_pixels(b.w);
              button_h = ui_pixels(b.h);
              break;
            }
          }
        }
      }
      if (view_id && !ext_id.empty()) {
        int anchor_x = 0, anchor_y = 0;
        Window child = 0;
        bool has_anchor = XTranslateCoordinates(watch_display, ev.xbutton.window,
                                               DefaultRootWindow(watch_display),
                                               button_x, button_y, &anchor_x, &anchor_y,
                                               &child) != 0;
        std::string clicked_ext = ext_id;
        CefPostTask(TID_UI, base::BindOnce(&action_ui_click_on_ui, view_id, clicked_ext,
                                           anchor_x, anchor_y, button_w, button_h, has_anchor));
      }
      continue;
    }
    if (ev.type != ConfigureNotify) continue;
    uint32_t view_id = 0;
    {
      std::lock_guard<std::mutex> lock(parents_lock);
      auto it = parents.find(ev.xconfigure.window);
      if (it != parents.end()) view_id = it->second;
    }
    if (view_id) CefPostTask(TID_UI, base::BindOnce(&resize_view, view_id, ev.xconfigure.width, ev.xconfigure.height));
  }
}

// ---------------------------------------------------------------------------
// Requests from Wine, on the UI thread

static void apply_user_agent(View* v, const std::string& ua) {
  const std::string major = std::to_string(CHROME_VERSION_MAJOR);
  const std::string full = std::to_string(CHROME_VERSION_MAJOR) + "." + std::to_string(CHROME_VERSION_MINOR) + "." +
                           std::to_string(CHROME_VERSION_BUILD) + "." + std::to_string(CHROME_VERSION_PATCH);
  CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
  p->SetString("userAgent", ua.empty() ? "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
                                         "Chrome/" + major + ".0.0.0 Safari/537.36 Edg/" + major + ".0.0.0" : ua);
  p->SetString("platform", "Win32");
  CefRefPtr<CefDictionaryValue> meta = CefDictionaryValue::Create();
  auto brands = [](const std::string& ver) {
    CefRefPtr<CefListValue> list = CefListValue::Create();
    const char* names[] = {"Microsoft Edge", "Chromium", "Not.A/Brand"};
    for (int i = 0; i < 3; i++) {
      CefRefPtr<CefDictionaryValue> b = CefDictionaryValue::Create();
      b->SetString("brand", names[i]);
      b->SetString("version", i == 2 ? std::string(ver.find('.') == std::string::npos ? "99" : "99.0.0.0") : ver);
      list->SetDictionary(i, b);
    }
    return list;
  };
  meta->SetList("brands", brands(major));
  meta->SetList("fullVersionList", brands(full));
  meta->SetString("fullVersion", full);
  meta->SetString("platform", "Windows");
  meta->SetString("platformVersion", "10.0.0");
  meta->SetString("architecture", "x86");
  meta->SetString("model", "");
  meta->SetBool("mobile", false);
  meta->SetString("bitness", "64");
  meta->SetBool("wow64", false);
  p->SetDictionary("userAgentMetadata", meta);
  devtools_call(v, "Network.setUserAgentOverride", p, nullptr);
  v->user_agent_params = p;
  frame_sessions_send(v, "Network.setUserAgentOverride", p);
}

static std::string user_agent_suffix;

// Run a program and wait for it: its exit status, or -1 if it could not be started
static int run_program(const std::vector<std::string>& argv) {
  std::vector<char*> args;  // prepared before fork: the child of a threaded process must not allocate
  for (const auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
  args.push_back(nullptr);
  pid_t pid = fork();
  if (pid < 0) return -1;
  if (!pid) {
    int null = open("/dev/null", O_RDWR);
    if (null >= 0) { dup2(null, 0); dup2(null, 1); dup2(null, 2); }
    execvp(args[0], args.data());
    _exit(127);
  }
  int status = 0;
  pid_t r;
  while ((r = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {}
  if (r != pid) return -1;
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// Print(): the page as PDF, handed to the printing system (CUPS) for the printer the application
// named, or the default one. Replies ok and a COREWEBVIEW2_PRINT_STATUS.
static void print_pdf_file(uint32_t view, uint32_t req, std::string path, std::string printer, int copies) {
  std::vector<std::string> lp = {"lp", "-s"};
  if (!printer.empty()) { lp.push_back("-d"); lp.push_back(printer); }
  if (copies > 1) { lp.push_back("-n"); lp.push_back(std::to_string(copies)); }
  lp.push_back(path);
  int rc = run_program(lp);
  int status = 0;  // SUCCEEDED
  if (rc != 0) {
    // no printing system, or no such printer (no default printer): PRINTER_UNAVAILABLE
    int known = printer.empty() ? run_program({"lpstat", "-d"}) : run_program({"lpstat", "-p", printer});
    status = (rc == 127 || rc < 0 || known != 0) ? 1 : 2;
  }
  hlog("print view=%u printer=%s copies=%d lp=%d status=%d", view, printer.c_str(), copies, rc, status);
  unlink(path.c_str());
  send_msg(make_msg(WV2_PRINT_RESULT, view, req, {status == 0 ? "1" : "0", std::to_string(status)}));
}

class PdfPrintCallback : public CefPdfPrintCallback {
 public:
  PdfPrintCallback(uint32_t view, uint32_t req, bool stream)
      : view_(view), req_(req), stream_(stream) {}
  PdfPrintCallback(uint32_t view, uint32_t req, std::string printer, int copies)
      : view_(view), req_(req), stream_(true), print_(true), printer_(std::move(printer)), copies_(copies) {}
  void OnPdfPrintFinished(const CefString& path, bool ok) override {
    if (ok && print_) {
      std::thread(print_pdf_file, view_, req_, path.ToString(), printer_, copies_).detach();
      return;
    }
    if (!ok) {
      send_msg(make_msg(WV2_PRINT_RESULT, view_, req_, {"0", print_ ? "2" : "print failed"}));
      if (stream_) unlink(path.ToString().c_str());
      return;
    }
    if (!stream_) {
      send_msg(make_msg(WV2_PRINT_RESULT, view_, req_, {"1", ""}));
      return;
    }
    std::string data;
    FILE* f = fopen(path.ToString().c_str(), "rb");
    if (f) {
      char buf[65536];
      size_t n;
      while ((n = fread(buf, 1, sizeof(buf), f)) > 0) data.append(buf, n);
      fclose(f);
    }
    unlink(path.ToString().c_str());
    if (data.empty()) send_msg(make_msg(WV2_PRINT_RESULT, view_, req_, {"0", "empty pdf"}));
    else send_msg(make_msg(WV2_PRINT_RESULT, view_, req_, {"1", data}));
  }
 private:
  uint32_t view_, req_;
  bool stream_, print_ = false;
  std::string printer_;
  int copies_ = 1;
  IMPLEMENT_REFCOUNTING(PdfPrintCallback);
};

class FaviconClient : public CefURLRequestClient {
 public:
  FaviconClient(uint32_t view, uint32_t req) : view_(view), req_(req) {}
  void OnRequestComplete(CefRefPtr<CefURLRequest> request) override {
    hlog("favicon_complete size=%zu status=%d", data_.size(), request ? (int)request->GetRequestStatus() : -1);
    if (request && request->GetRequestStatus() == UR_SUCCESS && !data_.empty())
      send_msg(make_msg(WV2_FAVICON_RESULT, view_, req_, {"1", data_}));
    else
      send_msg(make_msg(WV2_FAVICON_RESULT, view_, req_, {"0", "favicon fetch failed"}));
  }
  void OnUploadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
  void OnDownloadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
  void OnDownloadData(CefRefPtr<CefURLRequest>, const void* data, size_t len) override {
    hlog("favicon_data len=%zu", len);
    if (data_.size() < 4 * 1024 * 1024) data_.append(static_cast<const char*>(data), len);
  }
  bool GetAuthCredentials(bool, const CefString&, int, const CefString&, const CefString&,
                          CefRefPtr<CefAuthCallback>) override { return false; }
 private:
  uint32_t view_, req_;
  std::string data_;
  IMPLEMENT_REFCOUNTING(FaviconClient);
};

static void append_u32(std::string& out, uint32_t value) {
  out.append(reinterpret_cast<const char*>(&value), 4);
}
static void append_double(std::string& out, double value) {
  out.append(reinterpret_cast<const char*>(&value), 8);
}
static void append_lp_string(std::string& out, const std::string& value) {
  append_u32(out, (uint32_t)value.size());
  out += value;
}

struct CookieCollectState {
  std::string blob;
  int seen = 0;
  int total = -1;
  bool sent = false;
  uint32_t view = 0, req = 0;
};

static void send_cookie_result(const std::shared_ptr<CookieCollectState>& state) {
  if (state->sent) return;
  state->sent = true;
  std::string final_blob;
  append_u32(final_blob, (uint32_t)state->seen);
  final_blob += state->blob;
  send_msg(make_msg(WV2_COOKIES_RESULT, state->view, state->req, {"1", final_blob}));
}

class CookieVisitor : public CefCookieVisitor {
 public:
  explicit CookieVisitor(std::shared_ptr<CookieCollectState> state) : state_(std::move(state)) {}
  // Chromium releases the visitor once it has visited every cookie, or none
  ~CookieVisitor() override { send_cookie_result(state_); }
  bool Visit(const CefCookie& cookie, int count, int total, bool& delete_cookie) override {
    delete_cookie = false;
    std::string name = cookie.name.str ? CefString(&cookie.name).ToString() : "";
    std::string value = cookie.value.str ? CefString(&cookie.value).ToString() : "";
    std::string domain = cookie.domain.str ? CefString(&cookie.domain).ToString() : "";
    std::string path = cookie.path.str ? CefString(&cookie.path).ToString() : "";
    append_lp_string(state_->blob, name);
    append_lp_string(state_->blob, value);
    append_lp_string(state_->blob, domain);
    append_lp_string(state_->blob, path);
    uint32_t flags = (cookie.secure ? 1 : 0) | (cookie.httponly ? 2 : 0) | (cookie.has_expires ? 4 : 0);
    append_u32(state_->blob, flags);
    double expires = -1.0;
    if (cookie.has_expires)
      expires = (double)cookie.expires.val / 1000000.0 - 11644473600.0;
    append_double(state_->blob, expires);
    double same_site = 0.0;
    if (cookie.same_site == CEF_COOKIE_SAME_SITE_LAX_MODE) same_site = 1.0;
    else if (cookie.same_site == CEF_COOKIE_SAME_SITE_STRICT_MODE) same_site = 2.0;
    append_double(state_->blob, same_site);
    hlog("cookie_visit name=%s domain=%s path=%s total=%d", name.c_str(), domain.c_str(), path.c_str(), total);
    state_->seen = count + 1;
    state_->total = total;
    if (total >= 0 && state_->seen >= total) send_cookie_result(state_);
    return true;
  }
 private:
  std::shared_ptr<CookieCollectState> state_;
  IMPLEMENT_REFCOUNTING(CookieVisitor);
};

// ---- Profiles: WebView2 settings and site data of ICoreWebView2Profile ----

struct ProfileState {
  bool password_autosave = false;   // WebView2's defaults
  bool general_autofill = true;
  int color_scheme = 0;             // 0 follow the system, 1 light, 2 dark
  // sites that may have stored data, for ClearBrowsingData, with when they were last loaded
  // (ms since 1970)
  std::map<std::string, int64_t> origins;
  bool origins_loaded = false;
};

static int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
}
static std::map<std::string, ProfileState> profile_states;

// The folder of a view's profile; in-private profiles have none and are only kept in memory
static std::string view_profile_key(View* v) {
  std::string name = v->profile_name.empty() ? "Default" : v->profile_name;
  return v->in_private ? "private:" + name : g_profile_root + "/" + safe_profile_dir(name);
}

static ProfileState& profile_state(View* v) {
  std::string key = view_profile_key(v);
  ProfileState& st = profile_states[key];
  if (!st.origins_loaded) {
    st.origins_loaded = true;
    if (!v->in_private) {
      // lines of "origin<TAB>ms", appended as sites are loaded again
      if (FILE* f = fopen((key + "/wv2-origins").c_str(), "r")) {
        char line[1024];
        while (fgets(line, sizeof(line), f)) {
          line[strcspn(line, "\r\n")] = 0;
          char* tab = strchr(line, '\t');
          int64_t when = 0;
          if (tab) {
            *tab = 0;
            when = strtoll(tab + 1, nullptr, 10);
          }
          if (!*line) continue;
          int64_t& t = st.origins[line];
          if (when > t) t = when;
        }
        fclose(f);
      }
    }
  }
  return st;
}

// Chromium can clear storage only origin by origin: remember the origins a profile loaded,
// across runs, so that ClearBrowsingData also reaches data stored in an earlier run.
static void profile_note_origin(View* v, const std::string& url) {
  CefURLParts parts;
  if (!CefParseURL(url, parts)) return;
  std::string scheme = CefString(&parts.scheme).ToString(), host = CefString(&parts.host).ToString();
  if (host.empty() || scheme == "chrome" || scheme == "devtools" || scheme == "chrome-extension" ||
      scheme == "wv2-extension" || scheme == "file" || scheme == "data")
    return;
  std::string origin = scheme + "://" + host;
  std::string port = CefString(&parts.port).ToString();
  if (!port.empty()) origin += ":" + port;
  ProfileState& st = profile_state(v);
  int64_t now = now_ms();
  auto it = st.origins.find(origin);
  // written again only after an hour: ranged clears need no finer times
  bool write = it == st.origins.end() || now - it->second > 3600 * 1000;
  st.origins[origin] = now;
  if (!write || v->in_private) return;
  std::string key = view_profile_key(v);
  make_dirs(key);
  if (FILE* f = fopen((key + "/wv2-origins").c_str(), "a")) {
    fprintf(f, "%s\t%lld\n", origin.c_str(), (long long)now);
    fclose(f);
  }
}

static void set_bool_pref(CefRefPtr<CefRequestContext> ctx, const char* name, bool value) {
  if (!ctx || !ctx->CanSetPreference(name)) return;
  CefRefPtr<CefValue> val = CefValue::Create();
  val->SetBool(value);
  CefString error;
  if (!ctx->SetPreference(name, val, error)) hlog("pref %s: %s", name, error.ToString().c_str());
}

static void apply_color_scheme(View* v, int scheme) {
  CefRefPtr<CefDictionaryValue> params = CefDictionaryValue::Create();
  CefRefPtr<CefListValue> features = CefListValue::Create();
  CefRefPtr<CefDictionaryValue> f = CefDictionaryValue::Create();
  f->SetString("name", "prefers-color-scheme");
  f->SetString("value", scheme == 2 ? "dark" : scheme == 1 ? "light" : "");
  features->SetDictionary(0, f);
  params->SetList("features", features);
  devtools_call(v, "Emulation.setEmulatedMedia", params, nullptr);
  v->media_params = params;
  frame_sessions_send(v, "Emulation.setEmulatedMedia", params);
}

static void apply_profile_state(View* v) {
  if (!v || !v->browser || v->hidden_extension_tab) return;
  ProfileState& st = profile_state(v);
  CefRefPtr<CefRequestContext> ctx = v->browser->GetHost()->GetRequestContext();
  set_bool_pref(ctx, "history.saving_disabled", true);  // WebView2 keeps no browsing history
  // No pages loaded ahead for a site's speculation rules, as in WebView2: such a page may be
  // shown without a request that waits for NavigationStarting
  CefRefPtr<CefValue> never = CefValue::Create();
  CefString pref_error;
  never->SetInt(2);
  if (ctx && ctx->CanSetPreference("net.network_prediction_options") &&
      !ctx->SetPreference("net.network_prediction_options", never, pref_error))
    hlog("pref net.network_prediction_options: %s", pref_error.ToString().c_str());
  set_bool_pref(ctx, "credentials_enable_service", st.password_autosave);
  set_bool_pref(ctx, "autofill.profile_enabled", st.general_autofill);
  set_bool_pref(ctx, "autofill.credit_card_enabled", st.general_autofill);
  if (st.color_scheme) apply_color_scheme(v, st.color_scheme);
}

struct ClearOp {
  uint32_t view = 0, req = 0;
  int pending = 1;
  bool sent = false;
  void finish() {
    if (sent) return;
    sent = true;
    send_msg(make_msg(WV2_CLEAR_DATA_DONE, view, req, {"1"}));
  }
  void step() { if (--pending <= 0) finish(); }
};

// Deletes the cookies created within a time range
class RangeCookieDeleter : public CefCookieVisitor {
 public:
  RangeCookieDeleter(std::shared_ptr<ClearOp> op, int64_t start_ms, int64_t end_ms)
      : op_(std::move(op)), start_(start_ms), end_(end_ms) {}
  ~RangeCookieDeleter() override { op_->step(); }
  bool Visit(const CefCookie& cookie, int, int, bool& delete_cookie) override {
    // CEF times are microseconds since 1601
    int64_t created = cookie.creation.val / 1000 - 11644473600000LL;
    delete_cookie = (start_ < 0 || created >= start_) && (end_ < 0 || created <= end_);
    return true;
  }
 private:
  std::shared_ptr<ClearOp> op_;
  int64_t start_, end_;
  IMPLEMENT_REFCOUNTING(RangeCookieDeleter);
};

class DeleteCookiesDone : public CefDeleteCookiesCallback {
 public:
  explicit DeleteCookiesDone(std::shared_ptr<ClearOp> op) : op_(std::move(op)) {}
  void OnComplete(int) override { op_->step(); }
 private:
  std::shared_ptr<ClearOp> op_;
  IMPLEMENT_REFCOUNTING(DeleteCookiesDone);
};

// ICoreWebView2Profile::ClearBrowsingData: kinds are COREWEBVIEW2_BROWSING_DATA_KINDS, the
// range in ms since 1970, -1 for none. Chromium clears site storage origin by origin, not by
// age: with a range, the storage of the sites loaded within it is cleared; cookies go by when
// they were created; the HTTP cache is cleared when the range reaches the present.
static void clear_browsing_data(View* v, uint32_t req, uint32_t kinds, int64_t start_ms, int64_t end_ms) {
  enum : uint32_t {
    FILE_SYSTEMS = 1, INDEXED_DB = 2, LOCAL_STORAGE = 4, WEB_SQL = 8, CACHE_STORAGE = 16, ALL_DOM = 32,
    COOKIES = 64, ALL_SITE = 128, DISK_CACHE = 256, ALL_PROFILE = 16384, SERVICE_WORKERS = 32768,
    DOM = FILE_SYSTEMS | INDEXED_DB | LOCAL_STORAGE | WEB_SQL | CACHE_STORAGE | SERVICE_WORKERS,
  };
  if (kinds & ALL_PROFILE) kinds |= ALL_SITE | DISK_CACHE;
  if (kinds & ALL_SITE) kinds |= ALL_DOM | COOKIES;
  if (kinds & ALL_DOM) kinds |= DOM;
  std::string types;
  auto add = [&](uint32_t k, const char* t) {
    if (!(kinds & k)) return;
    if (!types.empty()) types += ",";
    types += t;
  };
  add(FILE_SYSTEMS, "file_systems");
  add(INDEXED_DB, "indexeddb");
  add(LOCAL_STORAGE, "local_storage");
  add(WEB_SQL, "websql");
  add(CACHE_STORAGE, "cache_storage");
  add(SERVICE_WORKERS, "service_workers");

  auto op = std::make_shared<ClearOp>();
  op->view = v->id;
  op->req = req;
  auto cdp = [&](const char* method, CefRefPtr<CefDictionaryValue> params) {
    int id = v->browser->GetHost()->ExecuteDevToolsMethod(0, method, params);
    if (id <= 0) return;
    op->pending++;
    v->cdp_callbacks[id] = [op](bool, const std::string&) { op->step(); };
  };
  bool ranged = start_ms >= 0 || end_ms >= 0;
  auto in_range = [&](int64_t t) { return (start_ms < 0 || t >= start_ms) && (end_ms < 0 || t <= end_ms); };
  ProfileState& st = profile_state(v);
  if (!types.empty()) {
    for (const auto& kv : st.origins) {
      if (ranged && !in_range(kv.second)) continue;
      CefRefPtr<CefDictionaryValue> params = CefDictionaryValue::Create();
      params->SetString("origin", kv.first);
      params->SetString("storageTypes", types);
      cdp("Storage.clearDataForOrigin", params);
    }
  }
  if ((kinds & DISK_CACHE) && (end_ms < 0 || end_ms >= now_ms() - 60000))
    cdp("Network.clearBrowserCache", nullptr);
  if (kinds & COOKIES) {
    if (CefRefPtr<CefCookieManager> mgr = view_cookie_manager(v)) {
      op->pending++;
      if (ranged) {
        // the deleter steps when Chromium releases it, also when nothing could be visited
        mgr->VisitAllCookies(new RangeCookieDeleter(op, start_ms, end_ms));
      } else if (!mgr->DeleteCookies("", "", new DeleteCookiesDone(op))) {
        op->step();
      }
    }
  }
  if (!ranged && (kinds & DOM) == DOM && (kinds & COOKIES)) {
    // nothing of these sites is left
    st.origins.clear();
    if (!v->in_private) remove((view_profile_key(v) + "/wv2-origins").c_str());
  }
  hlog("clear_browsing_data view=%u kinds=%u types=%s origins=%zu", v->id, kinds, types.c_str(), st.origins.size());
  op->step();  // everything is started
  CefPostDelayedTask(TID_UI, base::BindOnce([](std::shared_ptr<ClearOp> o) { o->finish(); }, op), 15000);
}

// A window opened by the page that the application did not take: a top-level browser window
// in the opener's profile
static void open_default_popup(uint32_t opener, std::string url, int width, int height) {
  auto it = views.find(opener);
  if (it == views.end() || !it->second) return;
  View* v = it->second;
  CefWindowInfo info;
  info.bounds = CefRect(0, 0, width > 0 ? width : 800, height > 0 ? height : 600);
  CefBrowserSettings settings;
  hlog("default_popup opener=%u url=%s", opener, url.c_str());
  CefBrowserHost::CreateBrowser(info, new Client(kPopupView), url, settings, nullptr,
                                v->request_context ? v->request_context : CefRequestContext::GetGlobalContext());
}

static void handle_msg(Msg m) {
  CEF_REQUIRE_UI_THREAD();
  std::lock_guard<std::recursive_mutex> state(state_lock);
  if (m.type == WV2_CREATE) {
    hlog("create view=%u parent=%s w=%s h=%s", m.view, m.str(0).c_str(), m.str(1).c_str(), m.str(2).c_str());
    View* v = new View;
    v->id = m.view;
    v->parent_xid = strtoul(m.str(0).c_str(), nullptr, 0);
    v->context_menus = m.num(4) != 0;
    v->accelerator_keys = m.num(5) != 0;
    if (!m.str(7).empty()) v->profile_name = m.str(7);
    v->in_private = m.num(8) != 0;
    v->script_locale = m.str(9);
    v->request_context = get_profile_context(v->profile_name, v->in_private, v->script_locale);
    hlog("profile view=%u name=%s private=%d locale=%s context=%s", v->id, v->profile_name.c_str(),
         v->in_private ? 1 : 0, v->script_locale.c_str(), v->request_context ? "custom" : "global");
    views[v->id] = v;
    int w = static_cast<int>(m.num(1)), h = static_cast<int>(m.num(2));
    {
      std::lock_guard<std::mutex> lock(parents_lock);
      parents[v->parent_xid] = v->id;
    }
    XSelectInput(watch_display, v->parent_xid, StructureNotifyMask);
    XFlush(watch_display);
    // The application's pixels may be larger than the screen's, and CEF wants units
    XWindowAttributes window;
    if (XGetWindowAttributes(watch_display, v->parent_xid, &window)) w = window.width, h = window.height;
    w = static_cast<int>(std::ceil(w / page_scale));
    h = static_cast<int>(std::ceil(h / page_scale));
    CefWindowInfo info;
    info.SetAsChild(v->parent_xid, CefRect(0, 0, w > 0 ? w : 1, h > 0 ? h : 1));
    CefBrowserSettings settings;
    settings.background_color = static_cast<cef_color_t>(strtoul(m.str(3).c_str(), nullptr, 10));
    v->client = new Client(v->id);
    CefBrowserHost::CreateBrowser(info, v->client, "about:blank", settings, nullptr, v->request_context);
    return;
  }

  auto it = views.find(m.view);
  View* v = it == views.end() ? nullptr : it->second;
  if (m.type == WV2_RESPONSE_CONTENT) return response_content_asked(m.view, m.req, strtoull(m.str(0).c_str(), nullptr, 10));
  if (m.type == WV2_RESPONSE_CONTENT_DROP) return response_content_drop(strtoull(m.str(0).c_str(), nullptr, 10));
  if (!v || !v->browser) return;
  CefRefPtr<CefBrowserHost> host = v->browser->GetHost();

  switch (m.type) {
    case WV2_CLOSE: {
      hlog("close view=%u", m.view);
      std::lock_guard<std::mutex> lock(parents_lock);
      parents.erase(v->parent_xid);
      status_bar_off.erase(v->parent_xid);
      host->CloseBrowser(true);
      break;
    }
    case WV2_NAVIGATE:
      hlog("navigate view=%u url=%s", m.view, m.str(0).c_str());
      v->app_navigation = m.num(1) == 0;
      v->history_steps = 0;
      v->browser->GetMainFrame()->LoadURL(map_file_url(m.str(0)));
      break;
    case WV2_NAVIGATE_STRING:
      hlog("navigate_string view=%u len=%zu", m.view, m.str(0).size());
      v->history_steps = 0;
      v->browser->GetMainFrame()->LoadURL("data:text/html;charset=utf-8;base64," +
                                          CefBase64Encode(m.str(0).data(), m.str(0).size()).ToString());
      break;
    case WV2_GO_BACK: history_go(v, -1); break;
    case WV2_GO_FORWARD: history_go(v, 1); break;
    case WV2_RELOAD: v->history_steps = 0; v->browser->Reload(); break;
    case WV2_STOP: v->history_steps = 0; v->stop_asked = v->nav_current; v->browser->StopLoad(); break;
    case WV2_FIND:
      if (!m.str(0).empty())
        v->browser->GetHost()->Find(m.str(0), m.num(1) != 0, m.num(2) != 0, m.num(3) != 0);
      break;
    case WV2_STOP_FIND: v->browser->GetHost()->StopFinding(m.num(0) != 0); break;
    case WV2_SAVE_AS_INFO: {
      CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
      p->SetString("expression", "[document.contentType, document.title, location.href]");
      p->SetBool("returnByValue", true);
      uint32_t view_id = m.view, req = m.req;
      devtools_then(v, "Runtime.evaluate", p, [view_id, req](bool ok, CefRefPtr<CefDictionaryValue> r) {
        CefRefPtr<CefDictionaryValue> res = ok && r ? r->GetDictionary("result") : nullptr;
        CefRefPtr<CefListValue> l = res && res->GetType("value") == VTYPE_LIST ? res->GetList("value") : nullptr;
        if (!l || l->GetSize() < 3) {
          send_msg(make_msg(WV2_SAVE_AS_INFO_RESULT, view_id, req, {"0"}));
          return;
        }
        send_msg(make_msg(WV2_SAVE_AS_INFO_RESULT, view_id, req,
                          {"1", l->GetString(0).ToString(), l->GetString(1).ToString(), l->GetString(2).ToString()}));
      });
      break;
    }
    case WV2_SAVE_AS: save_as_start(v, m.req, static_cast<int>(m.num(0)), m.str(1)); break;
    case WV2_NOTIFICATION_RESULT:   // id, handled by the application
      if (m.num(1)) break;
      page_notification_show_os(v, m.str(0));
      break;
    case WV2_NOTIFICATION_REPORT: {  // id, 0 shown, 1 clicked, 2 closed
      long kind = m.num(1);
      if (kind == 2) page_notification_close(v, m.str(0), false);
      else page_notification_event(v, m.str(0), kind ? "click" : "show");
      break;
    }
    case WV2_EXECUTE_SCRIPT: {
      uint32_t frame_id = m.fields.size() > 1 ? static_cast<uint32_t>(m.num(1)) : 0;
      hlog("execute_script view=%u frame=%u script=%.120s", m.view, frame_id, m.str(0).c_str());
      if (!frame_id) {
        CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
        p->SetString("expression", m.str(0));
        p->SetBool("returnByValue", true);
        // as in Edge, a script of the application has the rights of a click. Without a request it is a call
        // of a function the page gave to a host object
        p->SetBool("userGesture", m.req != 0);
        int id = 0;
        devtools_call(v, "Runtime.evaluate", p, &id);
        if (id) v->script_requests[id] = m.req;
        else send_msg(make_msg(WV2_SCRIPT_RESULT, m.view, m.req, {"0", "could not evaluate script"}));
        break;
      }
      execute_frame_script(v, frame_id, m.req, m.str(0));
      break;
    }
    case WV2_ADD_DOCUMENT_SCRIPT: {
      hlog("add_document_script view=%u script=%.80s", m.view, m.str(0).c_str());
      int id = document_script_add(v, m.str(0), "");
      v->document_script_requests[id] = m.req;
      break;
    }
    case WV2_REMOVE_DOCUMENT_SCRIPT: {
      document_script_remove(v, m.str(0));
      break;
    }
    case WV2_SET_HOST_OBJECTS: {
      std::string names;
      for (const auto& f : m.fields) names += (names.empty() ? "" : ",") + f;
      hlog("set_host_objects view=%u names=%s", m.view, names.c_str());
      v->host_objects = m.fields;
      register_bootstrap(v);
      std::string list = "[";
      for (size_t i = 0; i < m.fields.size(); i++) list += (i ? "," : "") + json_quote(m.fields[i]);
      run_in_page(v, "window.__wv2 && window.__wv2.names(" + list + "])");
      break;
    }
    case WV2_SET_FRAME_HOST_OBJECTS: {
      uint32_t frame_id = static_cast<uint32_t>(m.num(0));
      std::vector<std::string> names(m.fields.begin() + (m.fields.empty() ? 0 : 1), m.fields.end());
      v->frame_host_objects[frame_id] = names;
      if (CefRefPtr<CefFrame> frame = view_frame(v, frame_id)) frame->ExecuteJavaScript(frame_names_js(names), "", 0);
      break;
    }
    case WV2_ADD_RESOURCE_FILTER: {
      hlog("add_resource_filter view=%u filter=%s", m.view, m.str(0).c_str());
      std::lock_guard<std::mutex> lock(filters_lock);
      v->filters.push_back({m.str(0), m.fields.size() > 1 ? static_cast<int>(m.num(1)) : 0,
                            m.fields.size() > 2 ? static_cast<uint32_t>(m.num(2)) : ~0u});
      break;
    }
    case WV2_REMOVE_RESOURCE_FILTER: {
      std::lock_guard<std::mutex> lock(filters_lock);
      int context = m.fields.size() > 1 ? static_cast<int>(m.num(1)) : 0;
      for (auto f = v->filters.begin(); f != v->filters.end(); ++f)
        if (f->pattern == m.str(0) && f->context == context &&
            (m.fields.size() < 3 || f->kinds == static_cast<uint32_t>(m.num(2)))) {
          v->filters.erase(f);
          break;
        }
      break;
    }
    case WV2_SET_SETTINGS:
      v->context_menus = m.num(0) != 0;
      v->accelerator_keys = m.num(1) != 0;
      if (m.fields.size() >= 5) {
        bool web_messages = m.num(3) != 0, host_objects = m.num(4) != 0;
        bool error_page = v->error_page, pinch_zoom = v->pinch_zoom;
        if (m.fields.size() >= 9) {
          v->devtools_enabled = m.num(5) != 0;
          v->zoom_control = m.num(6) != 0;
          error_page = m.num(7) != 0;
          pinch_zoom = m.num(8) != 0;
        }
        if (m.fields.size() >= 10) status_bar_set(v->parent_xid, m.num(9) != 0);
        v->script_enabled = m.num(2) != 0;
        v->host_objects_allowed = host_objects;
        if (web_messages != v->web_messages || error_page != v->error_page || pinch_zoom != v->pinch_zoom) {
          v->web_messages = web_messages;
          v->error_page = error_page;
          v->pinch_zoom = pinch_zoom;
          register_bootstrap(v);  // takes effect in new documents
          std::vector<std::string> sessions;
          for (const auto& kv : v->frame_sessions) sessions.push_back(kv.first);
          for (const auto& session : sessions) session_add_bootstrap(v, session);
        }
      }
      break;
    case WV2_SET_EVENT_FLAGS:
      v->event_flags = static_cast<uint32_t>(m.num(0));
      if ((v->event_flags & 1024) && !v->workers_attached) {
        v->workers_attached = true;
        workers_auto_attach(v, "");
        for (const auto& kv : v->frame_sessions) workers_auto_attach(v, kv.first);
      }
      if (v->event_flags & 8192) failures_watch_start(v);
      break;
    case WV2_SW_WATCH:   // 1 service workers, 2 shared workers, 4 chrome.webview in service workers
      profile_watch_start(v, static_cast<uint32_t>(m.num(0)));
      break;
    case WV2_SW_LIST:   // replied once the registrations sent so far are complete
      if (v->sw_enabled) send_msg(make_msg(WV2_SW_LIST_RESULT, m.view, m.req));
      else {
        v->sw_list_requests.push_back(m.req);
        profile_watch_start(v, 1);
      }
      break;
    case WV2_WORKER_POST: {   // worker id, JSON
      auto w = v->workers.find(static_cast<uint32_t>(m.num(0)));
      if (w == v->workers.end()) break;
      CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
      p->SetString("expression", "self.__wv2_worker_dispatch && self.__wv2_worker_dispatch(" + m.str(1) + ")");
      devtools_session_send(v, w->second.session, "Runtime.evaluate", p);
      break;
    }
    case WV2_DOWNLOAD_ACTION: {
      uint32_t id = static_cast<uint32_t>(m.num(0));
      int action = static_cast<int>(m.num(1));
      auto cb = v->download_callbacks.find(id);
      if (cb != v->download_callbacks.end() && cb->second) {
        const bool broken = v->broken_downloads.count(id);
        if (action == 0 && !broken) cb->second->Cancel();
        else if (action == 1 && !broken) cb->second->Pause();
        else if (action == 2) {
          if (broken) download_part_return({m.view, id});
          v->broken_downloads.erase(id);
          cb->second->Resume();
        }
      }
      break;
    }
    case WV2_COOKIE_GET: {
      hlog("cookie_get view=%u req=%u url=%s", m.view, m.req, m.str(0).c_str());
      CefRefPtr<CefCookieManager> mgr = view_cookie_manager(v);
      auto state = std::make_shared<CookieCollectState>();
      state->view = m.view;
      state->req = m.req;
      if (!mgr) {
        send_msg(make_msg(WV2_COOKIES_RESULT, m.view, m.req, {"0", ""}));
        break;
      }
      bool started = mgr->VisitUrlCookies(CefString(m.str(0).c_str()), true, new CookieVisitor(state));
      hlog("cookie_get started=%d", started ? 1 : 0);
      if (!started && !state->sent) {
        state->sent = true;
        send_msg(make_msg(WV2_COOKIES_RESULT, m.view, m.req, {"0", ""}));
      }
      break;
    }
    case WV2_COOKIE_SET: {
      hlog("cookie_set url=%s name=%s domain=%s path=%s", m.str(0).c_str(), m.str(1).c_str(), m.str(3).c_str(), m.str(4).c_str());
      CefRefPtr<CefCookieManager> mgr = view_cookie_manager(v);
      if (!mgr) break;
      CefCookie cookie;
      CefString(&cookie.name).FromString(m.str(1));
      CefString(&cookie.value).FromString(m.str(2));
      CefString(&cookie.domain).FromString(m.str(3));
      CefString(&cookie.path).FromString(m.str(4));
      cookie.secure = m.num(5) != 0 ? 1 : 0;
      cookie.httponly = m.num(6) != 0 ? 1 : 0;
      int same_site = static_cast<int>(m.num(7));
      cookie.same_site = same_site == 1 ? CEF_COOKIE_SAME_SITE_LAX_MODE :
                         same_site == 2 ? CEF_COOKIE_SAME_SITE_STRICT_MODE :
                         CEF_COOKIE_SAME_SITE_NO_RESTRICTION;
      int has_expires = static_cast<int>(m.num(8));
      cookie.has_expires = has_expires ? 1 : 0;
      if (has_expires) {
        double expires = strtod(m.str(9).c_str(), nullptr);
        cookie.expires.val = (int64_t)((expires + 11644473600.0) * 1000000.0);
      } else {
        cookie.expires.val = 0;
      }
      cookie.creation.val = 0;
      cookie.last_access.val = 0;
      cookie.priority = CEF_COOKIE_PRIORITY_MEDIUM;
      bool set_ok = mgr->SetCookie(CefString(m.str(0).c_str()), cookie, nullptr);
      hlog("cookie_set ok=%d same_site=%d secure=%d expires=%d", set_ok ? 1 : 0, (int)cookie.same_site, cookie.secure, has_expires);
      break;
    }
    case WV2_SET_PROFILE_PREFS: {
      ProfileState& st = profile_state(v);
      st.password_autosave = m.num(0) != 0;
      st.general_autofill = m.num(1) != 0;
      int scheme = static_cast<int>(m.num(2));
      bool scheme_changed = scheme != st.color_scheme;
      st.color_scheme = scheme;
      hlog("profile_prefs view=%u password=%d autofill=%d scheme=%d", m.view, st.password_autosave ? 1 : 0,
           st.general_autofill ? 1 : 0, scheme);
      std::string key = view_profile_key(v);
      for (auto& kv : views) {
        View* o = kv.second;
        if (!o || !o->browser || o->hidden_extension_tab || view_profile_key(o) != key) continue;
        apply_profile_state(o);
        if (scheme_changed && !scheme) apply_color_scheme(o, 0);
      }
      break;
    }
    case WV2_CLEAR_BROWSING_DATA:
      clear_browsing_data(v, m.req, static_cast<uint32_t>(m.num(0)), m.num(1), m.num(2));
      break;
    case WV2_COOKIE_DELETE: {
      hlog("cookie_delete url=%s name=%s", m.str(0).c_str(), m.str(1).c_str());
      CefRefPtr<CefCookieManager> mgr = view_cookie_manager(v);
      if (!mgr) break;
      mgr->DeleteCookies(CefString(m.str(0).c_str()), CefString(m.str(1).c_str()), nullptr);
      break;
    }
    case WV2_SET_ZOOM: {
      // Chromium's range; the application hears of the factor it gets instead of one outside
      static const double low = log(0.25) / log(1.2), high = log(5.0) / log(1.2);
      double wanted = strtod(m.str(0).c_str(), nullptr);
      v->zoom_level = std::min(std::max(wanted, low), high);
      host->SetZoomLevel(v->zoom_level + v->scale_level);
      v->zoom_reported = v->zoom_level;
      if (fabs(wanted - v->zoom_level) >= 1e-4)
        send_msg(make_msg(WV2_ZOOM_CHANGED, v->id, 0, {wanted < low ? "0.25" : "5"}));
      break;
    }
    case WV2_SET_SCALE: {
      const double factor = strtod(m.str(0).c_str(), nullptr);
      if (!(factor > 0)) break;
      v->scale_level = factor == 1 ? 0 : log(factor) / log(1.2);
      hlog("set_scale view=%u factor=%g", m.view, factor);
      host->SetZoomLevel(v->zoom_reported + v->scale_level);   // also what the user chose stays
      break;
    }
    case WV2_SET_BACKGROUND: {
      unsigned int argb = static_cast<unsigned int>(strtoul(m.str(0).c_str(), nullptr, 10));
      hlog("set_background view=%u argb=%08x", m.view, argb);
      if (v->browser) {
        CefRefPtr<CefDictionaryValue> params = CefDictionaryValue::Create();
        CefRefPtr<CefDictionaryValue> color = CefDictionaryValue::Create();
        color->SetInt("r", static_cast<int>((argb >> 16) & 0xff));
        color->SetInt("g", static_cast<int>((argb >> 8) & 0xff));
        color->SetInt("b", static_cast<int>(argb & 0xff));
        color->SetInt("a", static_cast<int>((argb >> 24) & 0xff));
        params->SetDictionary("color", color);
        devtools_call(v, "Emulation.setDefaultBackgroundColorOverride", params, nullptr);
      }
      break;
    }
    case WV2_FOCUS:
      if (m.num(0)) {
        page_take_keyboard(host->GetWindowHandle());
        break;
      }
      focus_given = true;
      host->SetFocus(true);
      focus_given = false;
      focus_log(v, "set");
      break;
    case WV2_UNFOCUS:
      page_leave_keyboard(host->GetWindowHandle(), strtoul(m.str(0).c_str(), nullptr, 0));
      break;
    case WV2_EXTENSION_ADD: {
      std::string id = m.str(0), path = m.str(1);
      bool enabled = m.num(2) != 0;
      hlog("extension_add view=%u id=%s path=%s enabled=%d", m.view, id.c_str(), path.c_str(), enabled ? 1 : 0);
      View::ExtensionState st;
      st.id = id;
      st.path = path;
      st.enabled = enabled;
      v->extensions[id] = st;
      extension_update_view(v, id, path, enabled);
      if (enabled) apply_extension_scripts(v, id);
      else remove_extension_scripts(v, id);
      break;
    }
    case WV2_EXTENSION_ENABLE: {
      std::string id = m.str(0);
      bool enabled = m.num(1) != 0;
      auto it = v->extensions.find(id);
      hlog("extension_enable view=%u id=%s enabled=%d found=%d", m.view, id.c_str(), enabled ? 1 : 0,
           it != v->extensions.end() ? 1 : 0);
      if (it != v->extensions.end()) {
        if (enabled && !it->second.enabled) {
          it->second.enabled = true;
          extension_enable_view(v, id, true);
          apply_extension_scripts(v, id);
        } else if (!enabled && it->second.enabled) {
          it->second.enabled = false;
          remove_extension_scripts(v, id);
          extension_enable_view(v, id, false);
        }
      }
      break;
    }
    case WV2_EXTENSION_REMOVE: {
      std::string id = m.str(0);
      hlog("extension_remove view=%u id=%s", m.view, id.c_str());
      remove_extension_scripts(v, id);
      v->extensions.erase(id);
      extension_remove_view_extension(v, id);
      break;
    }
    case WV2_SET_USER_AGENT: {
      hlog("set_user_agent view=%u ua=%s", m.view, m.str(0).c_str());
      v->user_agent = m.str(0);
      apply_user_agent(v, v->user_agent);
      break;
    }
    case WV2_OPEN_DEVTOOLS: {
      devtools_window_open(host, 0, 0);
      break;
    }
    case WV2_POST_MESSAGE: {
      uint32_t frame_id = m.fields.size() > 1 ? static_cast<uint32_t>(m.num(1)) : 0;
      run_in_frame(v, frame_id, "window.__wv2 && window.__wv2.dispatch(" + m.str(0) + ")");
      break;
    }
    case WV2_POST_MESSAGE_OBJECTS: {
      // the renderer grants the paths, then dispatches the message (fs_post_objects)
      CefRefPtr<CefFrame> frame = view_frame(v, static_cast<uint32_t>(m.num(1)));
      if (!frame) break;
      CefRefPtr<CefProcessMessage> pm = CefProcessMessage::Create("wv2_post_objects");
      CefRefPtr<CefListValue> args = pm->GetArgumentList();
      CefRefPtr<CefListValue> objects = CefListValue::Create();
      size_t count = static_cast<size_t>(std::max(0L, m.num(2)));
      for (size_t i = 0; i < count && 6 + i * 4 < m.fields.size(); i++) {
        CefRefPtr<CefListValue> o = CefListValue::Create();
        o->SetInt(0, static_cast<int>(m.num(3 + i * 4)));
        o->SetInt(1, static_cast<int>(m.num(4 + i * 4)));
        o->SetString(2, m.str(5 + i * 4));
        o->SetString(3, m.str(6 + i * 4));
        objects->SetList(i, o);
      }
      args->SetString(0, m.str(0));
      args->SetList(1, objects);
      hlog("post_message_objects view=%u objects=%zu", m.view, count);
      frame->SendProcessMessage(PID_RENDERER, pm);
      break;
    }
    case WV2_POST_SHARED_BUFFER: {
      uint32_t frame_id = static_cast<uint32_t>(m.num(0));
      int access = static_cast<int>(m.num(1));
      std::string additional = m.str(2);
      std::string path = m.str(3);
      uint64_t size = (uint64_t)m.num(4);
      const std::string& bytes = m.str(5);
      std::string encoded = CefBase64Encode(bytes.empty() ? "" : bytes.data(), bytes.size()).ToString();
      hlog("post_shared_buffer view=%u frame=%u access=%d size=%llu path=%s", m.view, frame_id, access,
           (unsigned long long)size, path.c_str());
      if (!path.empty() && size > 0) {
        // the renderer grants the file, then dispatches (OnProcessMessageReceived)
        CefRefPtr<CefFrame> frame = view_frame(v, frame_id);
        if (frame) {
          CefRefPtr<CefProcessMessage> pm = CefProcessMessage::Create("wv2_shared_buffer");
          CefRefPtr<CefListValue> args = pm->GetArgumentList();
          args->SetString(0, path);
          args->SetDouble(1, static_cast<double>(size));
          args->SetInt(2, access);
          args->SetString(3, additional);
          args->SetString(4, encoded);
          frame->SendProcessMessage(PID_RENDERER, pm);
        }
      } else {
        run_in_frame(v, frame_id, "window.__wv2 && window.__wv2.dispatchSharedBuffer(" +
                     json_quote(encoded) + "," + json_quote(additional) + ")");
      }
      break;
    }
    case WV2_MOUSE_INPUT: {
      int kind = static_cast<int>(m.num(0));
      int vkeys = static_cast<int>(m.num(1));
      int data = static_cast<int>(m.num(2));
      CefMouseEvent ev;
      ev.x = from_pixels(m.num(3));
      ev.y = from_pixels(m.num(4));
      ev.modifiers = 0;
      if (vkeys & 0x4) ev.modifiers |= EVENTFLAG_SHIFT_DOWN;
      if (vkeys & 0x8) ev.modifiers |= EVENTFLAG_CONTROL_DOWN;
      if (vkeys & 0x1) ev.modifiers |= EVENTFLAG_LEFT_MOUSE_BUTTON;
      if (vkeys & 0x2) ev.modifiers |= EVENTFLAG_RIGHT_MOUSE_BUTTON;
      if (vkeys & 0x10) ev.modifiers |= EVENTFLAG_MIDDLE_MOUSE_BUTTON;
      switch (kind) {
        case 0x201: host->SendMouseClickEvent(ev, MBT_LEFT, false, 1); break;
        case 0x202: host->SendMouseClickEvent(ev, MBT_LEFT, true, 1); break;
        case 0x203: host->SendMouseClickEvent(ev, MBT_LEFT, false, 2); break;
        case 0x204: case 0xa4: host->SendMouseClickEvent(ev, MBT_RIGHT, false, 1); break;
        case 0x205: case 0xa5: host->SendMouseClickEvent(ev, MBT_RIGHT, true, 1); break;
        case 0x206: host->SendMouseClickEvent(ev, MBT_RIGHT, false, 2); break;
        case 0x207: host->SendMouseClickEvent(ev, MBT_MIDDLE, false, 1); break;
        case 0x208: host->SendMouseClickEvent(ev, MBT_MIDDLE, true, 1); break;
        case 0x209: host->SendMouseClickEvent(ev, MBT_MIDDLE, false, 2); break;
        case 0x20a: host->SendMouseWheelEvent(ev, 0, data); break;
        case 0x20e: host->SendMouseWheelEvent(ev, data, 0); break;
        case 0x2a3: host->SendMouseMoveEvent(ev, true); break;
        case 0x200: default: host->SendMouseMoveEvent(ev, false); break;
      }
      break;
    }
    case WV2_POINTER_INPUT: {
      int kind = static_cast<int>(m.num(0));
      CefMouseEvent ev;
      ev.x = from_pixels(m.num(4));
      ev.y = from_pixels(m.num(5));
      ev.modifiers = 0;
      if (kind == 0x246) host->SendMouseClickEvent(ev, MBT_LEFT, false, 1);
      else if (kind == 0x247) host->SendMouseClickEvent(ev, MBT_LEFT, true, 1);
      else host->SendMouseMoveEvent(ev, kind == 0x24a);
      break;
    }
    case WV2_SET_HIDDEN:
      host->WasHidden(m.num(0) != 0);
      break;
    case WV2_SET_MUTED:
      host->SetAudioMuted(m.num(0) != 0);
      break;
    case WV2_SET_VIRTUAL_HOST: {
      {
        std::lock_guard<std::mutex> lock(virtual_hosts_lock);
        v->virtual_hosts[m.str(0)] = {m.str(1), static_cast<int>(m.num(2))};
      }
      register_virtual_host_factory(v, m.str(0));
      break;
    }
    case WV2_CLEAR_VIRTUAL_HOST: {
      std::lock_guard<std::mutex> lock(virtual_hosts_lock);
      v->virtual_hosts.erase(m.str(0));
      break;
    }
    case WV2_NAVIGATE_REQUEST: {
      hlog("navigate_request view=%u url=%s method=%s", m.view, m.str(0).c_str(), m.str(1).c_str());
      v->history_steps = 0;
      CefRefPtr<CefRequest> req = CefRequest::Create();
      req->SetURL(map_file_url(m.str(0)));
      std::string method = m.str(1).empty() ? "GET" : m.str(1);
      req->SetMethod(method);
      CefRequest::HeaderMap headers;
      std::string raw = m.str(2);
      size_t pos = 0;
      while (pos < raw.size()) {
        size_t end = raw.find('\n', pos);
        if (end == std::string::npos) end = raw.size();
        std::string line = raw.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t colon = line.find(':');
        if (colon != std::string::npos) {
          std::string name = line.substr(0, colon), value = line.substr(colon + 1);
          while (!value.empty() && (value[0] == ' ' || value[0] == '\t')) value.erase(0, 1);
          if (!name.empty()) headers.insert({name, value});
        }
        pos = end + 1;
      }
      if (!headers.empty()) req->SetHeaderMap(headers);
      const std::string& body = m.str(3);
      if (!body.empty() && method != "GET" && method != "HEAD") {
        CefRefPtr<CefPostData> post = CefPostData::Create();
        CefRefPtr<CefPostDataElement> element = CefPostDataElement::Create();
        element->SetToBytes(body.size(), body.data());
        post->AddElement(element);
        req->SetPostData(post);
      }
      if (method == "GET" && headers.empty() && body.empty())
        v->browser->GetMainFrame()->LoadURL(map_file_url(m.str(0)));
      else
        v->browser->GetMainFrame()->LoadRequest(req);
      break;
    }
    case WV2_CDP_CALL: {
      std::string method = m.str(0), params = m.str(1);
      CefRefPtr<CefDictionaryValue> dict = CefDictionaryValue::Create();
      if (!params.empty() && params != "null") {
        CefRefPtr<CefValue> parsed = CefParseJSON(params, JSON_PARSER_RFC);
        if (parsed && parsed->GetType() == VTYPE_DICTIONARY) dict = parsed->GetDictionary();
      }
      if (app_shared_command(v, m.str(2), method, dict)) {
        send_msg(make_msg(WV2_CDP_RESULT, m.view, m.req, {"1", "{}"}));
        break;
      }
      if (!m.str(2).empty() && v->browser) {   // CallDevToolsProtocolMethodForSession
        int id = (1 << 29) + (v->next_session_msg++ & ((1 << 29) - 1));
        CefRefPtr<CefDictionaryValue> msg = CefDictionaryValue::Create();
        msg->SetInt("id", id);
        msg->SetString("method", method);
        msg->SetDictionary("params", dict);
        msg->SetString("sessionId", m.str(2));
        CefRefPtr<CefValue> value = CefValue::Create();
        value->SetDictionary(msg);
        std::string json = CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString();
        v->session_cdp_requests[id] = m.req;
        v->browser->GetHost()->SendDevToolsMessage(json.data(), json.size());
        break;
      }
      if (method == "ServiceWorker.disable") {   // it stays on for worker_origins
        v->app_watches_workers = false;
        send_msg(make_msg(WV2_CDP_RESULT, m.view, m.req, {"1", "{}"}));
        break;
      }
      if (method == "ServiceWorker.enable" && !v->app_watches_workers) {
        // the application is told of the workers there are only when it is turned on
        v->app_watches_workers = true;
        int off = v->browser->GetHost()->ExecuteDevToolsMethod(0, "ServiceWorker.disable", nullptr);
        if (off) v->own_root_ids.insert(off);
      }
      if (method == "Target.setDiscoverTargets") {
        bool on = dict->GetBool("discover");
        v->app_discovers = on;
        if (v->failures_watched || (v->profile_watch & 3)) {   // it stays on for these
          if (!on) {
            send_msg(make_msg(WV2_CDP_RESULT, m.view, m.req, {"1", "{}"}));
            break;
          }
          // the application is told of the targets there are only when it is turned on
          CefRefPtr<CefDictionaryValue> off = CefDictionaryValue::Create();
          off->SetBool("discover", false);
          devtools_session_send(v, "", method, off);
        }
      }
      int id = 0;
      devtools_call(v, method, dict, &id);
      if (id) v->cdp_requests[id] = m.req;
      else send_msg(make_msg(WV2_CDP_RESULT, m.view, m.req, {"0", "could not call method"}));
      break;
    }
    case WV2_CAPTURE_PREVIEW: {
      int format = static_cast<int>(m.num(0));
      CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
      View::Capture capture;
      capture.req = m.req;
      capture.jpeg = format == 1;
      if (m.num(1) > 0 && m.num(2) > 0) capture.scale = static_cast<double>(m.num(1)) / m.num(2);
      const bool jpeg = capture.jpeg && capture.scale == 1;
      p->SetString("format", jpeg ? "jpeg" : "png");
      if (jpeg) p->SetInt("quality", 90);
      p->SetBool("fromSurface", true);
      int id = 0;
      devtools_call(v, "Page.captureScreenshot", p, &id);
      if (id) v->capture_requests[id] = capture;
      else send_msg(make_msg(WV2_CAPTURE_RESULT, m.view, m.req, {"0", "could not capture"}));
      break;
    }
    case WV2_PRINT_TO_PDF: {
      std::string path = m.str(0);
      bool stream = path.empty();
      if (stream) path = "/tmp/wv2host-print-" + std::to_string(getpid()) + "-" + std::to_string(m.req) + ".pdf";
      CefPdfPrintSettings settings;
      settings.landscape = m.num(1) != 0;
      settings.print_background = m.num(2) != 0;
      double scale = strtod(m.str(3).c_str(), nullptr);
      settings.scale = scale > 0 ? scale : 1.0;
      double pw = strtod(m.str(4).c_str(), nullptr), ph = strtod(m.str(5).c_str(), nullptr);
      if (pw > 0) settings.paper_width = pw;
      if (ph > 0) settings.paper_height = ph;
      double mt = strtod(m.str(6).c_str(), nullptr), mb = strtod(m.str(7).c_str(), nullptr);
      double ml = strtod(m.str(8).c_str(), nullptr), mr = strtod(m.str(9).c_str(), nullptr);
      if (mt > 0 || mb > 0 || ml > 0 || mr > 0) {
        settings.margin_type = PDF_PRINT_MARGIN_CUSTOM;
        settings.margin_top = mt;
        settings.margin_bottom = mb;
        settings.margin_left = ml;
        settings.margin_right = mr;
      } else {
        settings.margin_type = PDF_PRINT_MARGIN_DEFAULT;
      }
      settings.display_header_footer = m.num(10) != 0;
      if (!m.str(11).empty()) CefString(&settings.page_ranges).FromString(m.str(11));
      if (settings.display_header_footer) {
        CefString(&settings.header_template).FromString("<span class=\"title\"></span>");
        CefString(&settings.footer_template).FromString("<span class=\"pageNumber\"></span>/<span class=\"totalPages\"></span>");
      }
      if (m.fields.size() > 12 && m.num(12) != 0)  // Print(): to a printer
        v->browser->GetHost()->PrintToPDF(path, settings,
            new PdfPrintCallback(v->id, m.req, m.fields.size() > 13 ? m.str(13) : "",
                                 m.fields.size() > 14 ? static_cast<int>(m.num(14)) : 1));
      else
        v->browser->GetHost()->PrintToPDF(path, settings, new PdfPrintCallback(v->id, m.req, stream));
      break;
    }
    case WV2_PRINT_UI:
      host->Print();
      break;
    case WV2_GET_FAVICON: {
      if (v->favicon_url.empty()) {
        send_msg(make_msg(WV2_FAVICON_RESULT, m.view, m.req, {"0", "no favicon"}));
        break;
      }
      if (v->favicon_url.compare(0, 5, "data:") == 0) {
        size_t comma = v->favicon_url.find(',');
        std::string data;
        if (comma != std::string::npos) {
          std::string meta = v->favicon_url.substr(0, comma);
          std::string payload = v->favicon_url.substr(comma + 1);
          if (meta.find(";base64") != std::string::npos) {
            CefRefPtr<CefBinaryValue> bin = CefBase64Decode(payload);
            if (bin) { data.resize(bin->GetSize()); if (!data.empty()) bin->GetData(data.data(), data.size(), 0); }
          } else {
            data = url_decode_path(payload);
          }
        }
        if (!data.empty()) send_msg(make_msg(WV2_FAVICON_RESULT, m.view, m.req, {"1", data}));
        else send_msg(make_msg(WV2_FAVICON_RESULT, m.view, m.req, {"0", "bad data url"}));
        break;
      }
      CefRefPtr<CefRequest> req = CefRequest::Create();
      req->SetURL(v->favicon_url);
      req->SetMethod("GET");
      CefURLRequest::Create(req, new FaviconClient(m.view, m.req), nullptr);
      break;
    }
    default: break;
  }
}

// Chromium opens a profile folder in one browser process only, and each application process has
// its own. The first application on a user data folder gets the folder's EBWebView; one that
// starts meanwhile gets EBWebView-2, the next EBWebView-3. A lock on a file in the folder says
// that it is taken: the kernel drops it when the browser ends, however it ends.
static const char profile_lock_name[] = "/wv2host.lock";
static const char profile_leaving = 'L';  // in the lock file: the application is gone

// Takes the lock of a profile folder. False when another browser has it; *leaving is then
// whether that one is about to end.
static bool lock_profile(const std::string& root, bool* leaving) {
  std::string path = root + profile_lock_name;
  *leaving = false;
  for (int tries = 0; tries < 10; tries++) {
    int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);  // enough for the lock
    if (fd < 0) {
      hlog("can't open %s: %s", path.c_str(), strerror(errno));
      return true;  // Chromium reports a folder it can't write to
    }
    int ret;
    while ((ret = flock(fd, LOCK_EX | LOCK_NB)) && errno == EINTR) {}
    if (ret && errno == EWOULDBLOCK) {
      char state = 0;
      *leaving = pread(fd, &state, 1, 0) == 1 && state == profile_leaving;
      close(fd);
      return false;
    }
    if (ret) {
      hlog("can't lock %s: %s", path.c_str(), strerror(errno));  // a file system without locks
      close(fd);
      return true;
    }
    // the folder may have been deleted and made again since the file was opened
    struct stat ours, current;
    if (fstat(fd, &ours) || stat(path.c_str(), &current) || ours.st_ino != current.st_ino ||
        ours.st_dev != current.st_dev) {
      close(fd);
      make_dirs(root);
      continue;
    }
    if (ftruncate(fd, 0)) hlog("can't clear %s: %s", path.c_str(), strerror(errno));
    g_profile_lock = fd;  // open until the process ends
    return true;
  }
  return true;
}

static void mark_profile_leaving() {
  if (g_profile_lock >= 0 && pwrite(g_profile_lock, &profile_leaving, 1, 0) != 1)
    hlog("can't mark the profile: %s", strerror(errno));
}

// Sets g_profile_root to the first profile folder no other browser has. One whose browser is
// about to end is waited for: an application started again at once keeps its sign-ins. A browser
// is marked as leaving only once its application is gone, so EBWebView is waited for a little
// in any case: an application that starts itself again may still be on its way out.
static bool take_profile(const std::string& user_data_folder) {
  const auto start = std::chrono::steady_clock::now();
  bool wait = true;
  for (int slot = 1; slot <= 64;) {
    std::string name = slot == 1 ? "EBWebView" : "EBWebView-" + std::to_string(slot);
    // Chromium resolves symbolic links in the profile paths but needs them below
    // root_cache_path, so when the folder is a link to another disk, like the launcher makes
    // it, its target is the root.
    std::string root = user_data_folder + "/" + name;
    make_dirs(root);
    if (char* real = realpath(root.c_str(), nullptr)) {
      root = real;
      free(real);
    }
    bool leaving;
    if (lock_profile(root, &leaving)) {
      if (slot > 1) hlog("the user data folder is in use: profile folder %s", name.c_str());
      g_profile_root = root;
      g_profile_folder = name;
      return true;
    }
    const auto waited = std::chrono::steady_clock::now() - start;
    // 20 s: longer than a browser takes that has to be ended, see read_ipc
    if (wait && leaving && waited >= std::chrono::seconds(20)) wait = false;
    if ((wait && leaving) || (slot == 1 && waited < std::chrono::seconds(1))) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      slot = 1;
      continue;
    }
    slot++;
  }
  return false;
}

static void ipc_closed_task() {
  if (views.empty()) {
    CefQuitMessageLoop();
    return;
  }
  for (auto& v : views)
    if (v.second->browser) v.second->browser->GetHost()->CloseBrowser(true);
}

static void read_ipc() {
  Msg m;
  while (read_msg(&m)) {
    if (m.type == WV2_REPLY || m.type == WV2_HOST_OBJECT_RESULT) {
      {
        std::lock_guard<std::mutex> lock(wait_lock);
        if (wait_pending.count(m.req)) {
          wait_replies[m.req] = m;
          wait_cond.notify_all();
          continue;
        }
      }
      ReplyCallback callback;
      {
        std::lock_guard<std::mutex> lock(async_lock);
        auto it = async_pending.find(m.req);
        if (it != async_pending.end()) {
          callback = std::move(it->second.callback);
          async_pending.erase(it);
        }
      }
      if (callback) callback(m);
      continue;
    }
    if (m.type == WV2_CLOSE) {
      // the UI thread may be waiting on this view's application: it will not answer now
      {
        std::lock_guard<std::mutex> lock(wait_lock);
        wait_closed_views.insert(m.view);
        wait_cond.notify_all();
      }
      // nor will it answer the requests still open: they end with the loader's answer for a
      // view that is gone
      std::vector<AsyncRequest> ended;
      {
        std::lock_guard<std::mutex> lock(async_lock);
        for (auto it = async_pending.begin(); it != async_pending.end();) {
          if (it->second.view == m.view) {
            ended.push_back(std::move(it->second));
            it = async_pending.erase(it);
          } else {
            ++it;
          }
        }
      }
      if (!ended.empty()) hlog("view %u closed with %zu requests open", m.view, ended.size());
      for (auto& request : ended)
        if (request.callback) request.callback(default_reply(request.type, request.view));
    }
    static const bool times = getenv("WV2HOST_LOG_TIMES") != nullptr;
    if (times) hlog("ipc_in type=%u view=%u req=%u", m.type, m.view, m.req);
    CefPostTask(TID_UI, base::BindOnce(&handle_msg, m));
  }
  ipc_closed = true;
  mark_profile_leaving();
  wait_cond.notify_all();
  CefPostTask(TID_UI, base::BindOnce(&ipc_closed_task));
  // the loader is gone: a shutdown that hangs must not keep the profile locked
  std::thread([] {
    std::this_thread::sleep_for(std::chrono::seconds(15));
    hlog("shutdown did not finish in 15 s; exiting");
    _exit(0);
  }).detach();
}

// Shared buffer files the browser process sent to this renderer, by one-time token: pages can
// map only these, not any path they name
struct SharedGrant {
  std::string path;
  uint64_t size = 0;
  int access = 0;
};
static std::map<std::string, SharedGrant> shared_grants;   // renderer main thread

class SharedV8Handler : public CefV8Handler {
 public:
  struct Mapping {
    void* memory = nullptr;
    size_t size = 0;
    bool writable = false;
    CefRefPtr<CefV8Value> buffer;
    std::vector<uint8_t> shadow;
  };
  std::vector<Mapping> mappings;

  void Clear() {
    for (auto& m : mappings) {
      if (m.memory) munmap(m.memory, m.size);
      m.memory = nullptr;
      m.buffer = nullptr;
    }
    mappings.clear();
  }

  bool Execute(const CefString& name, CefRefPtr<CefV8Value>, const CefV8ValueList& args,
               CefRefPtr<CefV8Value>& retval, CefString&) override {
    std::string fn = name.ToString();
    if (fn == "__wv2_nativeSharedMap") {
      retval = CefV8Value::CreateBool(false);
      if (args.size() < 4 || !args[0]->IsString() || !args[3]->IsArrayBuffer()) return true;
      auto grant = shared_grants.find(args[0]->GetStringValue().ToString());
      if (grant == shared_grants.end()) return true;
      SharedGrant granted = grant->second;
      shared_grants.erase(grant);
      std::string path = granted.path;
      uint64_t size64 = static_cast<uint64_t>(args[1]->GetDoubleValue() > 0 ? args[1]->GetDoubleValue()
                                                                              : args[1]->GetIntValue());
      int access = args[2]->GetIntValue();
      if (size64 != granted.size || access > granted.access) return true;
      size_t size = static_cast<size_t>(size64);
      void* buf = args[3]->GetArrayBufferData();
      size_t blen = args[3]->GetArrayBufferByteLength();
      if (!buf || size == 0 || blen < size || path.empty()) return true;
      int flags = access == 0 ? O_RDONLY : O_RDWR;
      int fd = open(path.c_str(), flags);
      if (fd < 0) return true;
      int prot = access == 0 ? PROT_READ : (PROT_READ | PROT_WRITE);
      void* mem = mmap(nullptr, size, prot, MAP_SHARED, fd, 0);
      close(fd);
      if (mem == MAP_FAILED) return true;
      Mapping m;
      m.memory = mem;
      m.size = size;
      m.writable = access != 0;
      m.buffer = args[3];
      m.shadow.resize(size);
      memcpy(buf, mem, size);
      memcpy(m.shadow.data(), mem, size);
      mappings.push_back(std::move(m));
      retval = CefV8Value::CreateBool(true);
      return true;
    }
    if (fn == "__wv2_nativeSharedRelease") {
      retval = CefV8Value::CreateBool(false);
      if (args.empty() || !args[0]->IsArrayBuffer()) return true;
      for (auto it = mappings.begin(); it != mappings.end(); ++it) {
        if (!it->buffer || !it->buffer->IsSame(args[0])) continue;
        if (it->memory) munmap(it->memory, it->size);
        it->buffer->NeuterArrayBuffer();
        mappings.erase(it);
        retval = CefV8Value::CreateBool(true);
        break;
      }
      return true;
    }
    if (fn == "__wv2_nativeSharedSync") {
      // 1: buffers remain, 2: one changed
      bool changed = false;
      for (auto& m : mappings) {
        if (!m.memory || !m.buffer) continue;
        void* js = m.buffer->GetArrayBufferData();
        if (!js) continue;
        uint8_t* j = static_cast<uint8_t*>(js);
        uint8_t* mm = static_cast<uint8_t*>(m.memory);
        uint8_t* sh = m.shadow.data();
        if (!m.writable) {
          if (memcmp(mm, sh, m.size) != 0) {
            memcpy(j, mm, m.size);
            memcpy(sh, mm, m.size);
            changed = true;
          }
          continue;
        }
        bool js_changed = memcmp(j, sh, m.size) != 0;
        bool map_changed = memcmp(mm, sh, m.size) != 0;
        changed = changed || js_changed || map_changed;
        if (js_changed && !map_changed) {
          memcpy(mm, j, m.size);
          memcpy(sh, j, m.size);
        } else if (!js_changed && map_changed) {
          memcpy(j, mm, m.size);
          memcpy(sh, mm, m.size);
        } else if (js_changed && map_changed) {
          for (size_t k = 0; k < m.size; k++) {
            uint8_t old = sh[k];
            uint8_t nv = (j[k] != old) ? j[k] : mm[k];
            if (mm[k] != old && j[k] == old) nv = mm[k];
            j[k] = mm[k] = sh[k] = nv;
          }
        }
      }
      retval = CefV8Value::CreateInt((mappings.empty() ? 0 : 1) | (changed ? 2 : 0));
      return true;
    }
    return false;
  }
  IMPLEMENT_REFCOUNTING(SharedV8Handler);
};

class UserGestureV8Handler : public CefV8Handler {
 public:
  bool Execute(const CefString&, CefRefPtr<CefV8Value>, const CefV8ValueList& args,
               CefRefPtr<CefV8Value>& retval, CefString&) override {
    CefRefPtr<CefV8Context> ctx = CefV8Context::GetCurrentContext();
    CefRefPtr<CefFrame> frame = ctx ? ctx->GetFrame() : nullptr;
    if (frame) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("wv2_user_gesture");
      msg->GetArgumentList()->SetBool(0, !args.empty() && args[0]->IsBool() && args[0]->GetBoolValue());
      frame->SendProcessMessage(PID_BROWSER, msg);
    }
    retval = CefV8Value::CreateUndefined();
    return true;
  }
  IMPLEMENT_REFCOUNTING(UserGestureV8Handler);
};

class NameChangedV8Handler : public CefV8Handler {
 public:
  bool Execute(const CefString&, CefRefPtr<CefV8Value>, const CefV8ValueList& args,
               CefRefPtr<CefV8Value>& retval, CefString&) override {
    CefRefPtr<CefV8Context> ctx = CefV8Context::GetCurrentContext();
    CefRefPtr<CefFrame> frame = ctx ? ctx->GetFrame() : nullptr;
    if (frame && !frame->IsMain() && !args.empty() && args[0]->IsString()) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("wv2_name_changed");
      msg->GetArgumentList()->SetString(0, args[0]->GetStringValue());
      frame->SendProcessMessage(PID_BROWSER, msg);
    }
    retval = CefV8Value::CreateUndefined();
    return true;
  }
  IMPLEMENT_REFCOUNTING(NameChangedV8Handler);
};

// window.close(). Chromium would end the page and leave a WebView that does nothing more, without asking
// anybody; for WebView2 it is a question to the application.
class WindowCloseV8Handler : public CefV8Handler {
 public:
  explicit WindowCloseV8Handler(CefRefPtr<CefV8Value> chromium) : chromium_(chromium) {}
  bool Execute(const CefString&, CefRefPtr<CefV8Value> self, const CefV8ValueList&,
               CefRefPtr<CefV8Value>& retval, CefString&) override {
    CefRefPtr<CefV8Context> ctx = CefV8Context::GetCurrentContext();
    CefRefPtr<CefFrame> frame = ctx ? ctx->GetFrame() : nullptr;
    retval = CefV8Value::CreateUndefined();
    if (!frame) return true;
    std::string url = frame->GetURL().ToString();
    if (url.rfind("chrome-extension:", 0) == 0 || url.rfind("devtools:", 0) == 0) {
      if (chromium_ && chromium_->IsFunction()) chromium_->ExecuteFunction(self, {});
      return true;
    }
    frame->SendProcessMessage(PID_BROWSER, CefProcessMessage::Create("wv2_window_close"));
    return true;
  }
 private:
  CefRefPtr<CefV8Value> chromium_;
  IMPLEMENT_REFCOUNTING(WindowCloseV8Handler);
};

class PermNotifyV8Handler : public CefV8Handler {
 public:
  bool Execute(const CefString&, CefRefPtr<CefV8Value>, const CefV8ValueList& args,
               CefRefPtr<CefV8Value>& retval, CefString&) override {
    if (!args.empty() && args[0]->IsInt()) {
      CefRefPtr<CefV8Context> ctx = CefV8Context::GetCurrentContext();
      CefRefPtr<CefFrame> frame = ctx ? ctx->GetFrame() : nullptr;
      if (frame) {
        CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("wv2_perm_intent");
        CefRefPtr<CefListValue> list = msg->GetArgumentList();
        if (list) list->SetInt(0, args[0]->GetIntValue());
        frame->SendProcessMessage(PID_BROWSER, msg);
      }
    }
    retval = CefV8Value::CreateUndefined();
    return true;
  }
  IMPLEMENT_REFCOUNTING(PermNotifyV8Handler);
};

// Custom schemes the application registered (WebView2 CustomSchemeRegistrations):
// "name,secure,authority" each. The browser process gets them as --wv2-scheme from
// Wine, and passes them on to its child processes, which register them too.
struct CustomScheme { std::string name; bool secure, authority; };
static std::vector<CustomScheme> g_custom_schemes;

static bool is_custom_scheme(const std::string& scheme) {
  for (const auto& cs : g_custom_schemes)
    if (cs.name == scheme) return true;
  return false;
}

static void parse_custom_scheme(const std::string& spec) {
  size_t a = spec.find(','), b = a == std::string::npos ? a : spec.find(',', a + 1);
  if (a == std::string::npos || b == std::string::npos || a == 0) return;
  CustomScheme cs{spec.substr(0, a), spec.substr(a + 1, b - a - 1) == "1", spec.substr(b + 1) == "1"};
  for (char& c : cs.name) c = (char)tolower((unsigned char)c);
  for (char c : cs.name)
    if (!isalnum((unsigned char)c) && c != '+' && c != '-' && c != '.') return;
  static const char* const builtin[] = {"http", "https", "file", "ftp", "data", "blob", "about",
                                        "javascript", "chrome", "devtools", "wv2-extension", "ws", "wss"};
  for (const char* b : builtin) if (cs.name == b) return;
  for (auto& e : g_custom_schemes) if (e.name == cs.name) return;
  g_custom_schemes.push_back(cs);
}

static void parse_custom_schemes(int argc, char* argv[]) {
  for (int i = 1; i < argc; i++) {
    if (!strncmp(argv[i], "--wv2-scheme=", 13)) parse_custom_scheme(argv[i] + 13);
    else if (!strncmp(argv[i], "--wv2-schemes=", 14)) {
      std::string all = argv[i] + 14;
      size_t start = 0;
      while (start <= all.size()) {
        size_t end = all.find(';', start);
        if (end == std::string::npos) end = all.size();
        if (end > start) parse_custom_scheme(all.substr(start, end - start));
        start = end + 1;
      }
    }
  }
}

// Add values to a comma-separated switch, after any the application passed.
static void append_list_switch(CefRefPtr<CefCommandLine> cl, const char* name, const char* values) {
  std::string v = cl->HasSwitch(name) ? cl->GetSwitchValue(name).ToString() : "";
  if (!v.empty()) v += ",";
  cl->AppendSwitchWithValue(name, v + values);
}

// A folder for data the engine can always rebuild, like its HTTP cache: under
// $XDG_CACHE_HOME rather than the application's user data folder, which is often
// inside the Wine prefix, so it is not backed up with it and stays on a Linux file system.
static std::string volatile_cache_dir(const std::string& profile_root) {
  std::string base;
  if (const char* x = getenv("XDG_CACHE_HOME"); x && *x == '/') base = x;
  else if (const char* h = getenv("HOME"); h && *h == '/') base = std::string(h) + "/.cache";
  else return "";
  unsigned long long hash = 1469598103934665603ULL;  // FNV-1a of the profile folder
  for (unsigned char c : profile_root) hash = (hash ^ c) * 1099511628211ULL;
  char name[32];
  snprintf(name, sizeof(name), "%016llx", hash);
  return base + "/wine-webview2/" + name;
}

static int remove_entry(const char* path, const struct stat*, int, struct FTW*) {
  return remove(path);
}

// The HTTP cache of each profile is under ~/.cache/wine-webview2, named by a hash of its
// folder, which is written in it: remove the caches of profiles that were deleted since.
static void prune_volatile_caches(const std::string& ours, const std::string& profile_root) {
  if (FILE* f = fopen((ours + "/profile").c_str(), "w")) {
    fputs(profile_root.c_str(), f);
    fclose(f);
  }
  std::string base = ours.substr(0, ours.rfind('/'));
  DIR* d = opendir(base.c_str());
  if (!d) return;
  std::vector<std::string> gone;
  while (struct dirent* e = readdir(d)) {
    std::string name = e->d_name;
    if (name.size() != 16 || name.find_first_not_of("0123456789abcdef") != std::string::npos) continue;
    std::string dir = base + "/" + name;
    if (dir == ours) continue;
    char owner[4096] = "";
    if (FILE* f = fopen((dir + "/profile").c_str(), "r")) {
      size_t n = fread(owner, 1, sizeof(owner) - 1, f);
      owner[n] = 0;
      fclose(f);
    }
    struct stat st;
    // a profile on a drive that is not mounted now is kept
    if (*owner == '/' && stat(owner, &st)) {
      std::string parent = owner;
      bool parent_there = false;
      while ((parent = parent.substr(0, parent.rfind('/'))).size() > 1) {
        if (!stat(parent.c_str(), &st)) { parent_there = true; break; }
      }
      std::string top = std::string(owner).substr(0, std::string(owner).find('/', 1));
      if (parent_there && parent != top && parent.rfind("/run/media", 0) != 0 && parent != "/mnt" &&
          parent != "/media")
        gone.push_back(dir);
    }
  }
  closedir(d);
  for (const auto& dir : gone) {
    hlog("removing the HTTP cache of a deleted profile: %s", dir.c_str());
    nftw(dir.c_str(), remove_entry, 16, FTW_DEPTH | FTW_PHYS);
  }
}

// Renderer side of FileSystemHandle objects posted with PostWebMessageAsJsonWithAdditionalObjects.
// The application grants a file or folder; the page gets a random token for it, and __wv2_fs
// only reaches paths below a granted one, read-only unless granted read-write.
struct FsGrant {
  std::string path;
  bool dir = false, rw = false;
};
static std::map<std::string, FsGrant> fs_grants;   // renderer main thread

static std::string fs_new_token() {
  unsigned char b[16] = {};
  int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd >= 0) {
    if (read(fd, b, sizeof(b)) != (ssize_t)sizeof(b)) memset(b, 0, sizeof(b));
    close(fd);
  }
  static const char hex[] = "0123456789abcdef";
  std::string t;
  for (unsigned char c : b) { t += hex[c >> 4]; t += hex[c & 15]; }
  return t;
}

static int fs_remove_entry(const char* path, const struct stat*, int, struct FTW*) { return remove(path); }

// chrome.webview.hostObjects.sync: __wv2_hostSync(view, object, member, argsJson) blocks until
// the application answers and returns the reply's JSON text
class HostSyncV8Handler : public CefV8Handler {
 public:
  bool Execute(const CefString&, CefRefPtr<CefV8Value>, const CefV8ValueList& args,
               CefRefPtr<CefV8Value>& retval, CefString& exception) override {
    if (args.size() < 4 || !args[1]->IsString() || !args[2]->IsString() || !args[3]->IsString()) {
      exception = "TypeError: bad arguments";
      return true;
    }
    std::string path = CefCommandLine::GetGlobalCommandLine()->GetSwitchValue("wv2-sync-socket").ToString();
    sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof(addr.sun_path)) {
      exception = "Error: synchronous host object calls are not available";
      return true;
    }
    memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, (sockaddr*)&addr, sizeof(addr))) {
      if (fd >= 0) close(fd);
      exception = "Error: synchronous host object calls are not available";
      return true;
    }
    // where the call comes from, as this renderer knows it: never what the page passes
    CefRefPtr<CefV8Context> context = CefV8Context::GetCurrentContext();
    CefRefPtr<CefBrowser> browser = context ? context->GetBrowser() : nullptr;
    CefRefPtr<CefFrame> frame = context ? context->GetFrame() : nullptr;
    int32_t browser_id = browser ? browser->GetIdentifier() : 0;
    std::string frame_ident = frame ? frame->GetIdentifier().ToString() : "";
    uint32_t ident_len = frame_ident.size();
    bool ok = fd_write_all(fd, &browser_id, 4) && fd_write_all(fd, &ident_len, 4) &&
              fd_write_all(fd, frame_ident.data(), frame_ident.size());
    for (int i = 1; ok && i < 4; i++) {
      std::string s = args[i]->GetStringValue().ToString();
      uint32_t len = s.size();
      ok = fd_write_all(fd, &len, 4) && fd_write_all(fd, s.data(), s.size());
    }
    std::string reply;
    ok = ok && fd_read_string(fd, &reply, 256u << 20);
    close(fd);
    if (!ok) { exception = "Error: the application did not answer"; return true; }
    retval = CefV8Value::CreateString(reply);
    return true;
  }
  IMPLEMENT_REFCOUNTING(HostSyncV8Handler);
};

class FsV8Handler : public CefV8Handler {
 public:
  bool Execute(const CefString& name, CefRefPtr<CefV8Value>, const CefV8ValueList& args,
               CefRefPtr<CefV8Value>& retval, CefString& exception) override {
    if (args.size() < 3 || !args[0]->IsString() || !args[1]->IsString() || !args[2]->IsString()) {
      exception = "TypeError: bad arguments";
      return true;
    }
    std::string op = args[0]->GetStringValue().ToString();
    auto grant = fs_grants.find(args[1]->GetStringValue().ToString());
    if (grant == fs_grants.end()) { exception = "NotAllowedError: unknown handle"; return true; }
    std::string rel = args[2]->GetStringValue().ToString(), path = grant->second.path;
    if (!rel.empty()) {
      if (!grant->second.dir) { exception = "TypeMismatchError: not a directory"; return true; }
      size_t start = 0;
      while (start <= rel.size()) {
        size_t end = rel.find('/', start);
        if (end == std::string::npos) end = rel.size();
        std::string part = rel.substr(start, end - start);
        if (part.empty() || part == "." || part == ".." || part.find('\0') != std::string::npos) {
          exception = "TypeError: Name is not allowed.";
          return true;
        }
        path += "/" + part;
        start = end + 1;
      }
    }
    bool rw = grant->second.rw;
    auto fail = [&](const char* fallback) {
      int e = errno;
      if (e == ENOENT || e == ENOTDIR) exception = "NotFoundError: A requested file or directory could not be found.";
      else if (e == EACCES || e == EPERM || e == EROFS) exception = "NotAllowedError: Permission denied.";
      else if (e == EISDIR) exception = "TypeMismatchError: The path is a directory.";
      else if (e == ENOTEMPTY || e == EEXIST) exception = "InvalidModificationError: The directory is not empty.";
      else exception = std::string("InvalidStateError: ") + fallback + ": " + strerror(e);
      return true;
    };
    struct stat st;
    if (op == "stat") {
      CefRefPtr<CefV8Value> o = CefV8Value::CreateObject(nullptr, nullptr);
      bool exists = stat(path.c_str(), &st) == 0;
      o->SetValue("exists", CefV8Value::CreateBool(exists), V8_PROPERTY_ATTRIBUTE_NONE);
      if (exists) {
        o->SetValue("dir", CefV8Value::CreateBool(S_ISDIR(st.st_mode)), V8_PROPERTY_ATTRIBUTE_NONE);
        o->SetValue("size", CefV8Value::CreateDouble(static_cast<double>(st.st_size)), V8_PROPERTY_ATTRIBUTE_NONE);
        o->SetValue("mtime", CefV8Value::CreateDouble(st.st_mtim.tv_sec * 1000.0 + st.st_mtim.tv_nsec / 1e6),
                    V8_PROPERTY_ATTRIBUTE_NONE);
      }
      retval = o;
      return true;
    }
    if (op == "read") {
      int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
      if (fd < 0) return fail("open");
      std::string data;
      char buf[65536];
      ssize_t n;
      while ((n = read(fd, buf, sizeof(buf))) > 0) data.append(buf, n);
      int e = errno;
      close(fd);
      if (n < 0) { errno = e; return fail("read"); }
      retval = CefV8Value::CreateArrayBufferWithCopy(data.empty() ? buf : data.data(), data.size());
      return true;
    }
    if (op == "list") {
      DIR* d = opendir(path.c_str());
      if (!d) return fail("opendir");
      CefRefPtr<CefV8Value> list = CefV8Value::CreateArray(0);
      int i = 0;
      while (struct dirent* de = readdir(d)) {
        std::string n = de->d_name;
        if (n == "." || n == "..") continue;
        bool is_dir = stat((path + "/" + n).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
        CefRefPtr<CefV8Value> e = CefV8Value::CreateArray(2);
        e->SetValue(0, CefV8Value::CreateString(n));
        e->SetValue(1, CefV8Value::CreateBool(is_dir));
        list->SetValue(i++, e);
      }
      closedir(d);
      retval = list;
      return true;
    }
    if (!rw) { exception = "NotAllowedError: Write permission was not granted."; return true; }
    if (op == "write") {
      if (stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) { errno = EISDIR; return fail("write"); }
      std::string tmp = path + ".wv2-XXXXXX";
      int fd = mkstemp(tmp.data());
      if (fd < 0) return fail("create");
      if (stat(path.c_str(), &st) == 0) fchmod(fd, st.st_mode & 07777);
      const char* p = nullptr;
      size_t len = 0;
      if (args.size() > 3 && args[3]->IsArrayBuffer()) {
        p = static_cast<const char*>(args[3]->GetArrayBufferData());
        len = args[3]->GetArrayBufferByteLength();
      }
      while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n <= 0) { int e = errno; close(fd); unlink(tmp.c_str()); errno = e; return fail("write"); }
        p += n;
        len -= n;
      }
      if (close(fd) || rename(tmp.c_str(), path.c_str())) { int e = errno; unlink(tmp.c_str()); errno = e; return fail("write"); }
      retval = CefV8Value::CreateBool(true);
      return true;
    }
    if (op == "touch") {
      int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
      if (fd < 0) return fail("create");
      close(fd);
      retval = CefV8Value::CreateBool(true);
      return true;
    }
    if (op == "mkdir") {
      if (mkdir(path.c_str(), 0777) && errno != EEXIST) return fail("mkdir");
      retval = CefV8Value::CreateBool(true);
      return true;
    }
    if (op == "remove") {
      if (rel.empty()) { exception = "NotAllowedError: The handle itself cannot be removed."; return true; }
      bool recursive = args.size() > 3 && args[3]->IsBool() && args[3]->GetBoolValue();
      if (lstat(path.c_str(), &st)) return fail("remove");
      if (S_ISDIR(st.st_mode)) {
        if (recursive ? nftw(path.c_str(), fs_remove_entry, 16, FTW_DEPTH | FTW_PHYS) : rmdir(path.c_str()))
          return fail("remove");
      } else if (unlink(path.c_str())) {
        return fail("remove");
      }
      retval = CefV8Value::CreateBool(true);
      return true;
    }
    exception = "TypeError: unknown operation";
    return true;
  }
  IMPLEMENT_REFCOUNTING(FsV8Handler);
};

// Grants the objects of a posted message and dispatches it to the page, in this order
static void fs_post_objects(CefRefPtr<CefFrame> frame, CefRefPtr<CefListValue> args) {
  std::string json = args->GetString(0).ToString(), descs = "[";
  CefRefPtr<CefListValue> objects = args->GetList(1);
  for (size_t i = 0; objects && i < objects->GetSize(); i++) {
    CefRefPtr<CefListValue> o = objects->GetList(i);
    if (i) descs += ",";
    if (!o || o->GetInt(0) < 0) { descs += "null"; continue; }
    FsGrant g;
    g.dir = o->GetInt(0) == 1;
    g.rw = o->GetInt(1) != 0;
    g.path = o->GetString(2).ToString();
    while (g.path.size() > 1 && g.path.back() == '/') g.path.pop_back();
    std::string token = fs_new_token();
    fs_grants[token] = g;
    descs += std::string("{\"kind\":\"") + (g.dir ? "directory" : "file") + "\",\"name\":" +
             json_quote(o->GetString(3).ToString()) + ",\"token\":\"" + token + "\",\"rw\":" + (g.rw ? "1" : "0") + "}";
  }
  descs += "]";
  CefRefPtr<CefV8Context> context = frame->GetV8Context();
  if (!context || !context->Enter()) return;
  CefRefPtr<CefV8Value> ret;
  CefRefPtr<CefV8Exception> exception;
  context->Eval("window.__wv2 && window.__wv2.dispatchWithObjects(" + json + "," + descs + ")", "", 0, ret, exception);
  context->Exit();
}

class App : public CefApp, public CefBrowserProcessHandler, public CefRenderProcessHandler {
 public:
  // Chromium's own browser services: an embedded control does not need them, and they write
  // and download a lot (component updates such as DRM and speech engines, metrics, the
  // optimization guide). Switches the application passed in its browser arguments come
  // first; the lists here are only added to.
  void OnBeforeCommandLineProcessing(const CefString& process_type,
                                     CefRefPtr<CefCommandLine> cl) override {
    if (!process_type.empty() || !cl) return;  // browser process only
    cl->AppendSwitch("disable-component-update");
    cl->AppendSwitch("disable-background-networking");
    cl->AppendSwitch("disable-breakpad");
    cl->AppendSwitch("no-default-browser-check");
    cl->AppendSwitch("no-pings");
    // windows opened without a click are the application's to refuse, in NewWindowRequested
    cl->AppendSwitch("disable-popup-blocking");
    append_list_switch(cl, "disable-features",
        "PersistentHistograms,MediaRouter,DialMediaRouteProvider,Translate,"
        "OptimizationHints,OptimizationHintsFetching,OptimizationGuideModelDownloading,"
        "OptimizationTargetPrediction,SegmentationPlatform,AutofillServerCommunication,"
        "InterestFeedContentSuggestions,CertificateTransparencyComponentUpdater,"
        // WebView2 raises PermissionRequested for every request: no prompts blocked for a
        // while after a site was dismissed or ignored a few times, no quieter prompts
        "BlockPromptsIfDismissedOften,BlockPromptsIfIgnoredOften,QuietNotificationPrompts,"
        "PermissionPredictions,PermissionGeolocationPredictions,"
        // pages kept for going back, or loaded ahead, are shown without OnBeforeBrowse: no
        // NavigationStarting, so the application could not cancel them
        "BackForwardCache,Prerender2");
    // EnvironmentOptions8 ScrollBarStyle FLUENT_OVERLAY: overlay scroll bars
    if (cl->HasSwitch("wv2-overlay-scrollbars")) append_list_switch(cl, "enable-features", "OverlayScrollbar");
    if (!cl->HasSwitch("disk-cache-dir") && !g_volatile_cache.empty())
      cl->AppendSwitchWithValue("disk-cache-dir", g_volatile_cache);
    else if (cl->HasSwitch("disk-cache-dir") && g_profile_folder != "EBWebView")
      // the application's own cache folder: not one for two browsers at once
      cl->AppendSwitchWithValue("disk-cache-dir",
                                cl->GetSwitchValue("disk-cache-dir").ToString() + "/" + g_profile_folder);
    if (!cl->HasSwitch("disk-cache-size"))
      cl->AppendSwitchWithValue("disk-cache-size", "104857600");  // 100 MB
  }
  std::map<CefV8Context*, CefRefPtr<SharedV8Handler>> shared_handlers;

  CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }
  CefRefPtr<CefRenderProcessHandler> GetRenderProcessHandler() override { return this; }
  void OnRegisterCustomSchemes(CefRawPtr<CefSchemeRegistrar> registrar) override {
    if (registrar) {
      registrar->AddCustomScheme("wv2-extension",
          CEF_SCHEME_OPTION_STANDARD | CEF_SCHEME_OPTION_SECURE |
          CEF_SCHEME_OPTION_CORS_ENABLED | CEF_SCHEME_OPTION_FETCH_ENABLED);
      for (auto& cs : g_custom_schemes) {
        int options = CEF_SCHEME_OPTION_CORS_ENABLED | CEF_SCHEME_OPTION_FETCH_ENABLED;
        if (cs.authority) options |= CEF_SCHEME_OPTION_STANDARD;
        if (cs.secure) options |= CEF_SCHEME_OPTION_SECURE;
        registrar->AddCustomScheme(cs.name, options);
      }
    }
  }
  void OnBeforeChildProcessLaunch(CefRefPtr<CefCommandLine> cl) override {
    if (cl && !sync_socket_path.empty()) cl->AppendSwitchWithValue("wv2-sync-socket", sync_socket_path);
    if (!cl || g_custom_schemes.empty()) return;
    std::string all;
    for (auto& cs : g_custom_schemes) {
      if (!all.empty()) all += ";";
      all += cs.name + "," + (cs.secure ? "1" : "0") + "," + (cs.authority ? "1" : "0");
    }
    cl->AppendSwitchWithValue("wv2-schemes", all);
  }
  // Another browser was started on this profile folder, which take_profile prevents unless the
  // folder can't be locked: open no window for it. Nobody would close that window, and it
  // would keep this browser running after its application.
  bool OnAlreadyRunningAppRelaunch(CefRefPtr<CefCommandLine>, const CefString&) override { return true; }
  void OnContextInitialized() override {
    CefRegisterSchemeHandlerFactory("wv2-extension", "", new ExtensionSchemeHandlerFactory());
    register_drive_file_factory(CefRequestContext::GetGlobalContext());
    send_msg(make_msg(WV2_READY, 0, 0, {std::to_string(WV2_PROTOCOL_VERSION), CEF_VERSION, g_profile_folder}));
    std::thread(read_ipc).detach();
  }
  void OnContextCreated(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, CefRefPtr<CefV8Context> context) override {
    if (!context) return;
    CefRefPtr<CefV8Value> global = context->GetGlobal();
    if (!global) return;
    CefRefPtr<SharedV8Handler> handler = new SharedV8Handler();
    CefRefPtr<CefV8Value> map_fn = CefV8Value::CreateFunction("__wv2_nativeSharedMap", handler);
    CefRefPtr<CefV8Value> sync_fn = CefV8Value::CreateFunction("__wv2_nativeSharedSync", handler);
    global->SetValue("__wv2_nativeSharedMap", map_fn, V8_PROPERTY_ATTRIBUTE_NONE);
    global->SetValue("__wv2_nativeSharedSync", sync_fn, V8_PROPERTY_ATTRIBUTE_NONE);
    global->SetValue("__wv2_nativeSharedRelease", CefV8Value::CreateFunction("__wv2_nativeSharedRelease", handler),
                     V8_PROPERTY_ATTRIBUTE_NONE);
    CefRefPtr<PermNotifyV8Handler> perm_handler = new PermNotifyV8Handler();
    CefRefPtr<CefV8Value> perm_fn = CefV8Value::CreateFunction("__wv2_nativePermNotify", perm_handler);
    global->SetValue("__wv2_nativePermNotify", perm_fn, V8_PROPERTY_ATTRIBUTE_NONE);
    global->SetValue("__wv2_nativeNameChanged",
                     CefV8Value::CreateFunction("__wv2_nativeNameChanged", new NameChangedV8Handler()),
                     V8_PROPERTY_ATTRIBUTE_NONE);
    global->SetValue("__wv2_hostSync", CefV8Value::CreateFunction("__wv2_hostSync", new HostSyncV8Handler()),
                     V8_PROPERTY_ATTRIBUTE_NONE);
    global->SetValue("__wv2_fs", CefV8Value::CreateFunction("__wv2_fs", new FsV8Handler()),
                     V8_PROPERTY_ATTRIBUTE_NONE);
    CefRefPtr<UserGestureV8Handler> gesture_handler = new UserGestureV8Handler();
    CefRefPtr<CefV8Value> gesture_fn = CefV8Value::CreateFunction("__wv2_nativeUserGesture", gesture_handler);
    global->SetValue("__wv2_nativeUserGesture", gesture_fn, V8_PROPERTY_ATTRIBUTE_NONE);
    if (frame && frame->IsMain())
      global->SetValue("close", CefV8Value::CreateFunction("close", new WindowCloseV8Handler(global->GetValue("close"))),
                       V8_PROPERTY_ATTRIBUTE_NONE);
    shared_handlers[context.get()] = handler;
    CefRefPtr<CefV8Value> eval_ret;
    CefRefPtr<CefV8Exception> eval_exception;
    context->Eval(CefString(permission_intent_wrapper_js()), CefString(""), 1, eval_ret, eval_exception);
  }
  bool OnProcessMessageReceived(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, CefProcessId,
                                CefRefPtr<CefProcessMessage> message) override {
    if (!frame) return false;
    if (message->GetName() == "wv2_post_objects") {
      fs_post_objects(frame, message->GetArgumentList());
      return true;
    }
    if (message->GetName() == "wv2_shared_buffer") {
      CefRefPtr<CefListValue> a = message->GetArgumentList();
      SharedGrant g;
      g.path = a->GetString(0).ToString();
      g.size = static_cast<uint64_t>(a->GetDouble(1));
      g.access = a->GetInt(2);
      std::string token = fs_new_token();
      shared_grants[token] = g;
      CefRefPtr<CefV8Context> context = frame->GetV8Context();
      if (!context || !context->Enter()) return true;
      CefRefPtr<CefV8Value> ret;
      CefRefPtr<CefV8Exception> exception;
      context->Eval("window.__wv2 && window.__wv2.dispatchSharedBufferFile(" + json_quote(token) + "," +
                    std::to_string(g.size) + "," + std::to_string(g.access) + "," +
                    json_quote(a->GetString(3).ToString()) + "," + json_quote(a->GetString(4).ToString()) + ")",
                    "", 0, ret, exception);
      context->Exit();
      return true;
    }
    return false;
  }
  void OnContextReleased(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefV8Context> context) override {
    if (!context) return;
    auto it = shared_handlers.find(context.get());
    if (it != shared_handlers.end()) {
      it->second->Clear();
      shared_handlers.erase(it);
    }
  }
  IMPLEMENT_REFCOUNTING(App);
};

// Chromium's zygote gives forked processes a new stack guard (--change-stack-guard-on-fork),
// so a frame set up before the fork, like this one, must not check it on return.
// a window may go before a request about it arrives: Xlib would end the process for that
static int x_error(Display*, XErrorEvent* e) {
  hlog("x_error code=%d request=%d.%d window=%lx", e->error_code, e->request_code, e->minor_code, e->resourceid);
  return 0;
}

__attribute__((no_stack_protector)) int main(int argc, char* argv[]) {
  CefMainArgs args(argc, argv);
  parse_custom_schemes(argc, argv);  // before any process registers its schemes
  CefRefPtr<App> app = new App();
  int code = CefExecuteProcess(args, app, nullptr);
  if (code >= 0) return code;  // a renderer, GPU or other Chromium process

  std::string cache = "/tmp/wv2host";
  std::string language;  // WebView2's Language option: the UI language and Accept-Language
  for (int i = 1; i < argc; i++) {
    if (!strncmp(argv[i], "--ipc-fd=", 9)) ipc_fd = atoi(argv[i] + 9);
    else if (!strncmp(argv[i], "--cache-path=", 13)) cache = argv[i] + 13;
    else if (!strncmp(argv[i], "--lang=", 7)) language = argv[i] + 7;
    else if (!strncmp(argv[i], "--force-device-scale-factor=", 28)) {
      std::istringstream in(argv[i] + 28);   // not atof, which goes by the locale
      in.imbue(std::locale::classic());
      double scale = 0;
      if (in >> scale && scale > 0) page_scale = scale;
    }
    else if (!strncmp(argv[i], "--drive-c=", 10)) {
      g_drive_c = argv[i] + 10;
      while (!g_drive_c.empty() && g_drive_c.back() == '/') g_drive_c.pop_back();
    }
  }
  if (ipc_fd < 0) {
    fprintf(stderr, "wv2host: started without --ipc-fd, nothing to do\n");
    return 1;
  }
  start_sync_server();
  atexit(stop_sync_server);
  XInitThreads();
  if (!(watch_display = XOpenDisplay(nullptr))) {
    fprintf(stderr, "wv2host: can't open the X display\n");
    return 1;
  }
  XSetErrorHandler(x_error);
  int event_base, error_base, major = 5, minor = 0;
  if (XFixesQueryExtension(watch_display, &event_base, &error_base) &&
      XFixesQueryVersion(watch_display, &major, &minor) &&
      XDamageQueryExtension(watch_display, &event_base, &error_base)) {
    major = minor = 1;
    if (XDamageQueryVersion(watch_display, &major, &minor) && (major > 1 || minor >= 1)) damage_event = event_base;
  }
  if (damage_event) clicks_init();    // page_windows is empty without
  std::thread(watch_parents).detach();

  CefSettings settings;
  settings.no_sandbox = true;
  settings.log_severity = LOGSEVERITY_WARNING;
  g_cache_root = cache;
  // Profiles live in EBWebView, as with Edge
  if (!take_profile(cache)) {
    fprintf(stderr, "wv2host: every profile folder in %s is in use\n", cache.c_str());
    return 1;
  }
  CefString(&settings.root_cache_path).FromString(g_profile_root);
  CefString(&settings.cache_path).FromString(g_profile_root + "/Default");
  if (!language.empty()) {
    CefString(&settings.locale).FromString(language);
    // navigator.language(s) and the Accept-Language header, as with Edge
    std::string list = language;
    size_t dash = language.find('-');
    if (dash != std::string::npos) list += "," + language.substr(0, dash);
    CefString(&settings.accept_language_list).FromString(list);
  }
  // Chromium keeps metrics in memory-mapped files of 4 MB in BrowserMetrics, new ones on each
  // run, for reports an embedded control never sends. A file in its place keeps them in memory.
  {
    make_dirs(g_profile_root);
    std::string metrics = g_profile_root + "/BrowserMetrics";
    struct stat st;
    if (!lstat(metrics.c_str(), &st) && S_ISDIR(st.st_mode)) {
      // only .pma files are there
      if (DIR* d = opendir(metrics.c_str())) {
        while (struct dirent* e = readdir(d)) {
          std::string n = e->d_name;
          if (n.size() > 4 && n.compare(n.size() - 4, 4, ".pma") == 0) unlink((metrics + "/" + n).c_str());
        }
        closedir(d);
      }
      rmdir(metrics.c_str());
    }
    unlink((g_profile_root + "/BrowserMetrics-spare.pma").c_str());
    if (lstat(metrics.c_str(), &st)) {
      int fd = open(metrics.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
      if (fd >= 0) close(fd);
    }
  }
  g_volatile_cache = volatile_cache_dir(g_profile_root);
  if (!g_volatile_cache.empty()) {
    make_dirs(g_volatile_cache);
    prune_volatile_caches(g_volatile_cache, g_profile_root);
  }
  // Chromium's own log only when debugging: otherwise it is a file that grows on every run
  if (const char* log = getenv("WV2HOST_LOG"); log && *log) {
    CefString(&settings.log_file).FromString(std::string(log) + ".chromium");
  } else {
    settings.log_severity = LOGSEVERITY_DISABLE;
  }
  // WV2HOST_DEBUG_PORT: DevTools over HTTP, for debugging the pages of an application
  if (const char* port = getenv("WV2HOST_DEBUG_PORT")) settings.remote_debugging_port = atoi(port);
  if (!CefInitialize(args, settings, app, nullptr)) return 1;
  if (XSetErrorHandler(x_error) != x_error) hlog("x_error handler was replaced");   // by what Chromium loads
  CefRunMessageLoop();
  // for the tests: a browser that takes its time to end
  if (const char* ms = getenv("WV2HOST_TEST_LEAVE_MS"))
    std::this_thread::sleep_for(std::chrono::milliseconds(atoi(ms)));
  os_notify_stop_monitor();
  for (auto& kv : profile_contexts) kv.second = nullptr;
  profile_contexts.clear();
  CefShutdown();
  return 0;
}
