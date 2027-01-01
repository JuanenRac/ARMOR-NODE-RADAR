// ARMOR-NODE-RADAR - the node's web panel and its JSON API.
// Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>. GPL-3.0-or-later.
//
// One dispatcher serves /api/v1/*: it checks the session, reads a bounded body, calls the handler for the method and path and answers
// JSON. Errors are short codes ({"error":"invalid"}), never sentences: the panel translates them into the eight languages.
// The panel itself (index.html, app.js, style.css) is embedded compressed in the firmware, so an update of the firmware updates it too.
#include "web_server.hpp"
#include "node_diag.hpp"
#include "node_guard.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
extern "C" {
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_https_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"
#include "mbedtls/sha256.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
}
#include "core/admin_sources.hpp"
#include "core/auth.hpp"
#include "core/body_guard.hpp"
#include "core/config_transfer.hpp"
#include "core/serial_bridge.hpp"
#include "core/zone_control.hpp"
#include "core/gpio_logic.hpp"
#include "core/fw_trust.hpp"
#include "core/image_board.hpp"
#include "core/json.hpp"
#include "core/sensitive_lock.hpp"
#include "core/web_policy.hpp"
#include "core/ld2450_command.hpp"
#include "core/radar_calibration.hpp"
#include "entropy.hpp"
#include "gpio_manager.hpp"
#include "light_sensor.hpp"
#include "log_buffer.hpp"
#include "metrics_page.hpp"
#include "mqtt_link.hpp"
#include "perimeter_rt.hpp"
#include "sensor_bridge.hpp"
#include "api_shared.hpp"
#include "clock_sync.hpp"
#include "gateway_rescue.hpp"
#include "github_update.hpp"
#include "store_client.hpp"
#include "network.hpp"
#include "psram_mem.hpp"
#include "node_control.hpp"
#include "node_store.hpp"
#include "req_watch.hpp"
#include "radar_manager.hpp"
#include "tls_cert.hpp"

extern const std::uint8_t index_html_gz_start[] asm("_binary_index_html_gz_start");
extern const std::uint8_t index_html_gz_end[] asm("_binary_index_html_gz_end");
extern const std::uint8_t app_js_gz_start[] asm("_binary_app_js_gz_start");
extern const std::uint8_t app_js_gz_end[] asm("_binary_app_js_gz_end");
extern const std::uint8_t style_css_gz_start[] asm("_binary_style_css_gz_start");
extern const std::uint8_t style_css_gz_end[] asm("_binary_style_css_gz_end");

namespace armor::web {
namespace {
// A whole Settings is more than a kilobyte: the task of the panel keeps its copies on the heap, never on its stack (it overflowed once).
std::unique_ptr<config::Settings> settings_copy() { return std::unique_ptr<config::Settings>(new config::Settings(store::settings())); }
using api::status_json;
using api::version_text;
constexpr char kTag[] = "armor-web";
constexpr char kCookie[] = "armor_session";
// The page over HTTPS gets its own cookie name: a browser will not let a plain-HTTP page overwrite a "Secure" cookie of the same name,
// so with one shared name a login over HTTP after one over HTTPS looked as if it did nothing.
constexpr char kCookieTls[] = "armor_session_tls";
constexpr std::size_t kMaxBody = 12 * 1024;
constexpr std::size_t kFirmwareSafetyCap = 0x800000;   // a sanity cap only: the real limit is the size of the slot, read from the partition (image_too_big_for_slot)

std::mutex g_lock;
std::mutex g_setup_lock;
auth::SessionTable g_sessions;
auth::LoginThrottle g_throttle;
auth::LoginThrottle g_user_throttle;   // the wrong passwords of one person, from any address
config::Settings g_started_with;
httpd_handle_t g_server = nullptr;       // plain HTTP, port 80
httpd_handle_t g_tls_server = nullptr;   // HTTPS, port 443, when the settings ask for it
tlscert::Material g_material;

// Whether a request came over TLS: it arrived on the HTTPS server.
bool is_tls(httpd_req_t* r) { return g_tls_server != nullptr && r->handle == g_tls_server; }
std::string cookie_name(httpd_req_t* r) { return is_tls(r) ? kCookieTls : kCookie; }

std::uint64_t now_ms() { return static_cast<std::uint64_t>(esp_timer_get_time()) / 1000ULL; }

// ---- answering -----------------------------------------------------------------------------------------------------------------

const char* status_line(int code) {
  switch (code) {
    case 200: return "200 OK";
    case 400: return "400 Bad Request";
    case 401: return "401 Unauthorized";
    case 403: return "403 Forbidden";
    case 404: return "404 Not Found";
    case 408: return "408 Request Timeout";
    case 409: return "409 Conflict";
    case 413: return "413 Payload Too Large";
    case 422: return "422 Unprocessable Entity";
    case 429: return "429 Too Many Requests";
    case 500: return "500 Internal Server Error";
    case 503: return "503 Service Unavailable";
    default: return "500 Internal Server Error";
  }
}

void security_headers(httpd_req_t* r) {
  httpd_resp_set_hdr(r, "Cache-Control", "no-store");
  httpd_resp_set_hdr(r, "X-Content-Type-Options", "nosniff");
  httpd_resp_set_hdr(r, "X-Frame-Options", "DENY");
  httpd_resp_set_hdr(r, "Referrer-Policy", "no-referrer");
  httpd_resp_set_hdr(r, "Content-Security-Policy", "default-src 'self'; img-src 'self' data:; style-src 'self'; script-src 'self'; frame-ancestors 'none'");
}

esp_err_t send_json(httpd_req_t* r, int code, const std::string& body) {
  security_headers(r);
  httpd_resp_set_status(r, status_line(code));
  httpd_resp_set_type(r, "application/json");
  return httpd_resp_send(r, body.c_str(), static_cast<ssize_t>(body.size()));
}

esp_err_t send_error(httpd_req_t* r, int code, const char* error) {
  json::Writer w;
  w.begin_object().field("error", error).end_object();
  return send_json(r, code, w.str());
}

esp_err_t send_ok(httpd_req_t* r, bool restart_required = false) {
  json::Writer w;
  w.begin_object().field("ok", true).field("restart_required", restart_required).end_object();
  return send_json(r, 200, w.str());
}

esp_err_t send_asset(httpd_req_t* r, const std::uint8_t* begin, const std::uint8_t* end, const char* type) {
  security_headers(r);
  httpd_resp_set_hdr(r, "Cache-Control", "no-cache");
  httpd_resp_set_hdr(r, "Content-Encoding", "gzip");
  httpd_resp_set_type(r, type);
  return httpd_resp_send(r, reinterpret_cast<const char*>(begin), static_cast<ssize_t>(end - begin));
}

// ---- reading the request ------------------------------------------------------------------------------------------------------

std::string header(httpd_req_t* r, const char* name) {
  const std::size_t length = httpd_req_get_hdr_value_len(r, name);
  if (length == 0 || length > 1024) return "";
  std::string value(length + 1, '\0');
  if (httpd_req_get_hdr_value_str(r, name, value.data(), value.size()) != ESP_OK) return "";
  value.resize(std::strlen(value.c_str()));
  return value;
}

// The session token of a request: the cookie, or "Authorization: Bearer".
std::string token_of(httpd_req_t* r) {
  const std::string cookies = header(r, "Cookie");
  const std::string key = cookie_name(r) + "=";
  std::size_t at = 0;
  while (at < cookies.size()) {
    while (at < cookies.size() && (cookies[at] == ' ' || cookies[at] == ';')) ++at;
    if (cookies.compare(at, key.size(), key) == 0) {
      const std::size_t start = at + key.size(), end = cookies.find(';', start);
      return cookies.substr(start, end == std::string::npos ? std::string::npos : end - start);
    }
    at = cookies.find(';', at);
    if (at == std::string::npos) break;
  }
  const std::string bearer = header(r, "Authorization");
  if (bearer.compare(0, 7, "Bearer ") == 0) return bearer.substr(7);
  return "";
}

std::uint32_t source_of(httpd_req_t* r) {
  sockaddr_in6 address{};
  socklen_t length = sizeof address;
  if (getpeername(httpd_req_to_sockfd(r), reinterpret_cast<sockaddr*>(&address), &length) != 0) return 0;
  if (address.sin6_family == AF_INET) return ntohl(reinterpret_cast<sockaddr_in*>(&address)->sin_addr.s_addr);
  // an IPv4 address that lwIP reports in its IPv6 form (::ffff:a.b.c.d)
  return ntohl(*reinterpret_cast<const std::uint32_t*>(&address.sin6_addr.s6_addr[12]));
}

bool read_body(httpd_req_t* r, std::string& body, std::size_t limit = kMaxBody) {
  body.clear();
  if (r->content_len > limit) return false;
  body.resize(r->content_len);
  std::size_t got = 0;
  // Two limits (core/body_guard.hpp): fifteen seconds without a byte, because a client that announces a body and sends nothing used to keep the only thread of the server here for ever; and a total
  // one (20 s plus 1 s per KB), so that one byte now and then does not keep that thread either.
  bodyguard::BodyClock pace(esp_timer_get_time(), bodyguard::json_total_us(r->content_len));
  while (got < r->content_len) {
    if (pace.over(esp_timer_get_time())) return false;
    const int n = httpd_req_recv(r, body.data() + got, r->content_len - got);
    if (n == HTTPD_SOCK_ERR_TIMEOUT) { if (pace.stalled(esp_timer_get_time())) return false; continue; }
    if (n <= 0) return false;
    pace.got_data(esp_timer_get_time());
    got += static_cast<std::size_t>(n);
  }
  return true;
}

// What a handler left unread of the body (it refused the request before reading it, or gave up on it) is read away here, with a time limit and before the answer's connection is reused. The
// server's own clean-up would read it with none: a client that sends a byte every few seconds kept the thread of the server for as long as it liked, however early the request was refused (no
// session, a wrong login, a body that is too large). When the limit passes, the connection is closed (an error from the handler does that).
esp_err_t finish_body(httpd_req_t* r, esp_err_t result) {
  if (r->content_len == 0) return result;
  const bool done = bodyguard::drain([r](char* buffer, std::size_t size) { return httpd_req_recv(r, buffer, size); }, [] { return static_cast<std::int64_t>(esp_timer_get_time()); }, HTTPD_SOCK_ERR_TIMEOUT);
  if (done) return result;
  ESP_LOGW(kTag, "a request body was not read to its end in time: the connection is closed");
  return ESP_FAIL;
}

// The body as a JSON object, or an error already sent.
bool read_json(httpd_req_t* r, json::Value& document, std::size_t limit = kMaxBody) {
  std::string body;
  if (!read_body(r, body, limit)) { send_error(r, 413, "too_large"); return false; }
  if (!json::parse(body, document) || !document.is_object()) { send_error(r, 400, "not_json"); return false; }
  return true;
}

// ---- sessions -------------------------------------------------------------------------------------------------------------------

struct Who {
  bool ok = false;
  std::string user;
  auth::Role role = auth::Role::kViewer;
  std::string token;
};

Who authenticate(httpd_req_t* r) {
  Who who;
  who.token = token_of(r);
  if (who.token.empty()) return who;
  std::lock_guard<std::mutex> guard(g_lock);
  const auth::Session* session = g_sessions.touch(who.token, now_ms());
  if (session == nullptr) return who;
  who.ok = true;
  who.user = session->user;
  who.role = session->role;
  return who;
}

// Answers the request with an error and returns false unless the caller is signed in (and an administrator when `admin`).
bool require(httpd_req_t* r, Who& who, bool admin, bool writes) {
  if (store::users_empty()) { send_error(r, 403, "setup_required"); return false; }
  who = authenticate(r);
  if (!who.ok) { send_error(r, 401, "unauthorized"); return false; }
  // A request that changes anything must carry a header a web page from another site cannot add without permission.
  if (writes && header(r, "X-Requested-With") != "armor") { send_error(r, 403, "forbidden"); return false; }
  if (admin && who.role != auth::Role::kAdmin) { send_error(r, 403, "forbidden"); return false; }
  return true;
}

// httpd_resp_set_hdr keeps only a pointer to the header's text, not a copy of it, so that text must stay alive until the response is actually
// sent - which happens back in the caller, after this function has returned. The cookie is therefore written into a string the CALLER owns
// (cookie_out), not one of this function's own locals (one was tried first: the cookie came out as a few bytes of whatever used that stack
// slot next - the login looked to succeed but no browser ever kept a session, found for real on a radar node's own panel).
void start_session(httpd_req_t* r, const std::string& user, auth::Role role, std::string& cookie_out, bool remember = false) {
  std::uint8_t bytes[24];
  random_bytes(bytes, sizeof bytes);
  const std::string token = auth::to_hex(bytes, sizeof bytes);
  {
    std::lock_guard<std::mutex> guard(g_lock);
    g_sessions.create(token, user, role, now_ms(), remember);
  }
  const int max_age = remember ? 30 * 24 * 3600 : 1800;
  cookie_out = cookie_name(r) + "=" + token + "; " + webpolicy::cookie_attributes(is_tls(r), max_age);
  httpd_resp_set_hdr(r, "Set-Cookie", cookie_out.c_str());
}

// ---- handlers -----------------------------------------------------------------------------------------------------------------------

esp_err_t get_session(httpd_req_t* r) {
  const Who who = authenticate(r);
  const std::unique_ptr<config::Settings> s_held = settings_copy();
  const config::Settings& s = *s_held;
  const network::Status n = network::status();
  json::Writer w;
  w.begin_object().field("setup", store::users_empty()).field("authenticated", who.ok).field("user", who.ok ? who.user : "").field("role", who.ok ? auth::to_text(who.role) : "")
      .field("node_id", s.node_id).field("language", s.language).field("version", version_text()).field("setup_ssid", n.ap_setup ? n.ap_ssid : "").field("mac", n.mac)
      .field("kind", "radar").field("board", board::kId).field("cert_sha256", tls_status().fingerprint).field("ethernet", board::kHasEthernet).end_object();
  return send_json(r, 200, w.str());
}

// The node's own limit on wrong passwords per minute (system.login_limit_per_minute: 30 by default, 0 for none), read from the settings each time somebody tries to sign in.
unsigned login_limit() { return static_cast<unsigned>(settings_copy()->login_limit_per_minute); }

// The answer when the node as a whole has seen too many wrong passwords this minute.
esp_err_t send_minute_wait(httpd_req_t* r, unsigned wait_s) {
  json::Writer w;
  w.begin_object().field("error", "too_many_attempts").field("wait_s", static_cast<int>(wait_s)).end_object();
  return send_json(r, 429, w.str());
}

esp_err_t post_setup(httpd_req_t* r) {
  // A login or a set-up, like every request that changes something, must carry the header a page from another site cannot add: another site could otherwise sign a person in to an account it chose.
  if (header(r, "X-Requested-With") != "armor") return send_error(r, 403, "forbidden");
  if (!store::users_empty()) return send_error(r, 403, "forbidden");
  json::Value in;
  if (!read_json(r, in)) return ESP_OK;
  const std::uint32_t source = source_of(r);
  bool address_blocked = false;
  unsigned minute_wait = 0;
  {
    // only the counting is done under the lock: the answer is sent after it, or a slow browser would hold up everybody who has a session
    std::lock_guard<std::mutex> guard(g_lock);
    address_blocked = !g_throttle.allowed(source, now_ms());
    g_throttle.set_minute_limit(login_limit());
    if (!g_throttle.minute_allowed(now_ms())) minute_wait = g_throttle.minute_wait_s(now_ms());
  }
  if (address_blocked) return send_error(r, 429, "too_many_attempts");
  if (minute_wait != 0) return send_minute_wait(r, minute_wait);
  const std::string code = in.string_or("code", "");
  if (!auth::same_text(code, store::setup_code())) {
    {
      std::lock_guard<std::mutex> guard(g_lock);
      g_throttle.failure(source, now_ms());
      g_throttle.minute_failure(now_ms());
    }
    return send_error(r, 403, "wrong_code");
  }
  const std::string user = in.string_or("user", ""), password = in.string_or("password", "");
  const std::unique_ptr<config::Settings> s_held = settings_copy();
  config::Settings& s = *s_held;
  bool changed = false;
  // The address, for whichever connection the node will use: automatic unless the first screen gave a fixed one. It is checked with the rest of the settings below.
  const json::Value* ip = in.get("ip");
  const bool fixed_address = ip != nullptr && ip->is_object() && !ip->bool_or("dhcp", true);
  if (fixed_address) {
    changed = true;
    s.ip.dhcp = false;
    s.ip.address = ip->string_or("address", "");
    s.ip.netmask = ip->string_or("netmask", s.ip.netmask);
    s.ip.gateway = ip->string_or("gateway", "");
    s.ip.dns1 = ip->string_or("dns1", "");
    s.ip.dns2 = ip->string_or("dns2", "");
  }
  const std::string wifi_ssid = in.string_or("wifi_ssid", ""), wifi_password = in.string_or("wifi_password", "");
  if (!board::kHasEthernet || !wifi_ssid.empty()) {
    // A board with no cable needs a way in for after the setup: the Wi-Fi network it is to join, and its own network (named after the board and keyed with the
    // setup code the administrator has just used; it can be changed in the panel) so it can always be reached. A board WITH a cable may be given a Wi-Fi network
    // here too (the cable is then not used): it is how a node is set up on a bench with no cable. Nothing is created if this is refused.
    if (wifi_ssid.empty()) return send_error(r, 422, "wifi_required");
    s.uplink = config::Uplink::kWifi;
    s.sta.enabled = true; s.sta.ssid = wifi_ssid; s.sta.password = wifi_password;
    if (!board::kHasEthernet && !s.ap.enabled) {
      s.ap.enabled = true;
      s.ap.ssid = "ARMOR-" + netplan::upper(store::mac_tail());
      s.ap.security = config::WifiSecurity::kWpa2;
      s.ap.password = code;
    }
    changed = true;
  }
  if (changed) {
    const config::Problems problems = config::validate(s);
    if (!problems.empty()) {
      json::Writer w;
      w.begin_object().field("error", "invalid").key("problems").raw(api::problems_json(problems)).end_object();
      return send_json(r, 422, w.str());
    }
  }
  auth::Result result;
  {
    // The plain port and the HTTPS one can both be answering a set-up at the same moment: "there is still no administrator" and "create the first one" are one step, so two cannot be made.
    std::lock_guard<std::mutex> once(g_setup_lock);
    result = store::users_empty() ? store::user_add(user, password, auth::Role::kAdmin) : auth::Result::kExists;
  }
  if (result == auth::Result::kExists) return send_error(r, 403, "forbidden");
  if (result == auth::Result::kInvalidName) return send_error(r, 422, "invalid_name");
  if (result == auth::Result::kWeakPassword) return send_error(r, 422, "weak_password");
  if (result != auth::Result::kOk) return send_error(r, 500, "storage");
  const std::string language = in.string_or("language", "");
  if (config::language_is_known(language) && language != s.language) { s.language = language; changed = true; }
  if (changed) store::save_settings(s);
  else if (!store::settings_are_stored()) store::save_settings(s);   // keep the first settings from now on
  {
    std::lock_guard<std::mutex> guard(g_lock);
    g_throttle.success(source);
  }
  ESP_LOGI(kTag, "setup complete: the administrator \"%s\" exists; the node restarts to close the setup network", user.c_str());
  std::string cookie;
  start_session(r, user, auth::Role::kAdmin, cookie);
  restart_after(4000);
  return send_ok(r, true);
}

esp_err_t post_login(httpd_req_t* r) {
  // A login or a set-up, like every request that changes something, must carry the header a page from another site cannot add: another site could otherwise sign a person in to an account it chose.
  if (header(r, "X-Requested-With") != "armor") return send_error(r, 403, "forbidden");
  if (store::users_empty()) return send_error(r, 403, "setup_required");
  json::Value in;
  if (!read_json(r, in, bodyguard::kLoginBodyMax)) return ESP_OK;   // nobody has signed in yet: a kilobyte is plenty
  const std::uint32_t source = source_of(r);
  const std::string user = in.string_or("user", ""), password = in.string_or("password", "");
  // Wrong passwords are counted for the person as well as for the address: a guess against one account is slowed down wherever it comes from, and behind the server's proxy (where every
  // request has the same address) one mistyped name does not stop everybody.
  const std::uint32_t person = auth::user_key(user);
  bool blocked = false;
  unsigned blocked_wait = 0, minute_wait = 0;
  {
    std::lock_guard<std::mutex> guard(g_lock);
    const bool address_ok = g_throttle.allowed(source, now_ms()), person_ok = g_user_throttle.allowed(person, now_ms());
    if (!address_ok || !person_ok) {
      const unsigned by_address = address_ok ? 0u : g_throttle.wait_s(source, now_ms()), by_person = person_ok ? 0u : g_user_throttle.wait_s(person, now_ms());
      blocked = true;
      blocked_wait = by_address > by_person ? by_address : by_person;
    } else {
      // However many addresses and names are tried, the node as a whole lets through only so many wrong passwords per minute.
      g_throttle.set_minute_limit(login_limit());
      if (!g_throttle.minute_allowed(now_ms())) minute_wait = g_throttle.minute_wait_s(now_ms());
    }
  }
  if (blocked) {
    json::Writer w;
    w.begin_object().field("error", "too_many_attempts").field("wait_s", static_cast<int>(blocked_wait)).end_object();
    return send_json(r, 429, w.str());
  }
  if (minute_wait != 0) return send_minute_wait(r, minute_wait);
  auth::Role role = auth::Role::kViewer;
  if (!store::user_verify(user, password, role)) {
    {
      std::lock_guard<std::mutex> guard(g_lock);
      g_throttle.failure(source, now_ms());
      g_throttle.minute_failure(now_ms());
      g_user_throttle.failure(person, now_ms());
    }
    return send_error(r, 401, "wrong_credentials");
  }
  {
    std::lock_guard<std::mutex> guard(g_lock);
    g_throttle.success(source);
    g_user_throttle.success(person);
  }
  std::string cookie;
  start_session(r, user, role, cookie, in.bool_or("remember", false));
  return send_ok(r);
}

esp_err_t post_logout(httpd_req_t* r) {
  // Like every request that changes something, it must carry the header a page from another site cannot add: another site could otherwise sign the person out.
  if (header(r, "X-Requested-With") != "armor") return send_error(r, 403, "forbidden");
  const std::string token = token_of(r);
  if (!token.empty()) {
    std::lock_guard<std::mutex> guard(g_lock);
    g_sessions.end(token);
  }
  const std::string expired = cookie_name(r) + "=; " + webpolicy::cookie_attributes(is_tls(r), 0);
  httpd_resp_set_hdr(r, "Set-Cookie", expired.c_str());
  return send_ok(r);
}

esp_err_t get_config(httpd_req_t* r) {
  Who who;
  if (!require(r, who, false, false)) return ESP_OK;
  return send_json(r, 200, api::config_get_json());
}

// The password of the signed-in administrator, asked again; wrong ones are counted like those of a login. False when an error was sent.
bool same_password(httpd_req_t* r, const Who& who, const std::string& password) {
  const std::uint32_t source = source_of(r), person = auth::user_key(who.user);
  bool blocked = false;
  {
    std::lock_guard<std::mutex> guard(g_lock);
    blocked = !g_throttle.allowed(source, now_ms()) || !g_user_throttle.allowed(person, now_ms());
  }
  if (blocked) { send_error(r, 429, "too_many_attempts"); return false; }
  auth::Role role = auth::Role::kViewer;
  const bool good = store::user_verify(who.user, password, role) && role == auth::Role::kAdmin;
  {
    std::lock_guard<std::mutex> guard(g_lock);
    if (good) { g_throttle.success(source); g_user_throttle.success(person); }
    else { g_throttle.failure(source, now_ms()); g_user_throttle.failure(person, now_ms()); }
  }
  if (!good) send_error(r, 403, "wrong_password");   // not 401: the session is still good
  return good;
}

// What a session alone may not do (sensitive_lock.hpp): over HTTPS and with the password again, unless security.sensitive_lock is off. False when an error was sent.
bool sensitive_gate(httpd_req_t* r, const Who& who) {
  std::string password;
  switch (sensitive::decide(settings_copy()->sensitive_lock, is_tls(r), header(r, sensitive::kPasswordHeader), password)) {
    case sensitive::Verdict::kOpen: return true;
    case sensitive::Verdict::kNeedsHttps: send_error(r, 403, "https_required"); return false;
    case sensitive::Verdict::kNeedsPassword: send_error(r, 403, "password_required"); return false;
    case sensitive::Verdict::kCheckPassword: break;
  }
  return same_password(r, who, password);
}

// The download of the settings. The key that signs the orders of the server is in it only when asked for (?order_key=1).
esp_err_t get_config_export(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, false)) return ESP_OK;
  if (!sensitive_gate(r, who)) return ESP_OK;
  bool order_key = false;
  char query[48];
  if (httpd_req_get_url_query_str(r, query, sizeof query) == ESP_OK) {
    char value[4];
    order_key = httpd_query_key_value(query, "order_key", value, sizeof value) == ESP_OK && std::strcmp(value, "1") == 0;
  }
  return send_json(r, 200, api::config_export_json(order_key));
}

esp_err_t put_config(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  std::string body;
  if (!read_body(r, body)) return send_error(r, 413, "too_large");
  // A list of networks that would shut out the person who is saving it is refused: they would need a factory reset to come back.
  {
    json::Value document;
    if (json::parse(body, document) && document.is_object()) {
      // Switching a protection off (or replacing the key of the orders) needs the same lock as what it protects.
      sensitive::Protections on;
      {
        const std::unique_ptr<config::Settings> held = settings_copy();
        on = {held->sensitive_lock, held->ota_require_sig, held->control_require_sig, false};
        on.ota_check_board = held->ota_check_board;
        on.ota_require_board_mark = held->ota_require_board_mark;
        on.web_mode = config::to_text(held->web);
        on.admin_sources = held->admin_sources;
        on.brokers = sensitive::broker_list(held->mqtt);
      }
      if (sensitive::loosens(document, on) && !sensitive_gate(r, who)) return ESP_OK;
      const json::Value* web = document.get("web");
      if (web != nullptr && web->is_object() && web->get("admin_sources") != nullptr) {
        const std::string wanted = web->string_or("admin_sources", "");
        if (adminsrc::valid_list(wanted) && !adminsrc::allowed(source_of(r), wanted) && !gatewayrescue::admits_source(source_of(r))) return send_error(r, 422, "would_lock_out");
      }
    }
  }
  config::Problems problems;
  bool restart_required = false;
  switch (api::put_config(body, problems, restart_required)) {
    case api::PutResult::kSaved:
      ESP_LOGI(kTag, "settings saved by \"%s\"", who.user.c_str());
      return send_ok(r, restart_required);
    case api::PutResult::kInvalid: {
      json::Writer w;
      w.begin_object().field("error", "invalid").key("problems").raw(api::problems_json(problems)).end_object();
      return send_json(r, 422, w.str());
    }
    case api::PutResult::kStorage: break;
  }
  return send_error(r, 500, "storage");
}

esp_err_t get_wifi_scan(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, false)) return ESP_OK;
  std::string data, error;
  if (!api::wifi_scan_json(data, error)) return send_error(r, 503, error.empty() ? "scan_failed" : error.c_str());
  return send_json(r, 200, data);
}

esp_err_t get_status(httpd_req_t* r) {
  Who who;
  if (!require(r, who, false, false)) return ESP_OK;
  return send_json(r, 200, status_json());
}

esp_err_t get_pins(httpd_req_t* r) {
  Who who;
  if (!require(r, who, false, false)) return ESP_OK;
  const std::unique_ptr<config::Settings> s_held = settings_copy();
  const config::Settings& s = *s_held;
  json::Writer w;
  w.begin_object().key("catalog").begin_array();
  for (int gpio = board::kFirstGpio; gpio <= board::kLastGpio; ++gpio) {
    const board::PinInfo info = board::pin_info(gpio);
    if (info.reason == board::Reserved::kNoSuchPin) continue;
    const char* use = info.use == board::PinUse::kFree ? "free" : info.use == board::PinUse::kCaution ? "caution" : info.use == board::PinUse::kSdCard ? "sd" : "reserved";
    const char* reason = info.reason == board::Reserved::kFlash ? "flash" : info.reason == board::Reserved::kPsram ? "psram" : info.reason == board::Reserved::kUsb ? "usb"
                       : info.reason == board::Reserved::kEthernet ? "ethernet" : info.reason == board::Reserved::kCamera ? "camera" : "";
    w.begin_object().field("gpio", gpio).field("use", use).field("reason", reason).field("on_header", info.on_header).field("adc1", info.adc1).end_object();
  }
  w.end_array().key("live").begin_array();
  for (const pins::Live& live : pins::snapshot(s.node_id)) {
    w.begin_object().field("name", live.name).field("gpio", live.gpio).field("mode", live.mode).field("report", live.report).field("on", live.on).field("percent", live.percent)
        .key("value").number(live.value, 3).field("has_value", live.has_value).field("fell_back", live.fell_back).field("topic_state", live.topic_state).field("topic_set", live.topic_set).end_object();
  }
  w.end_array().end_object();
  return send_json(r, 200, w.str());
}

esp_err_t post_pin_command(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  json::Value in;
  if (!read_json(r, in)) return ESP_OK;
  const pins::Outcome outcome = pins::command(in.string_or("name", ""), in.string_or("command", ""));
  if (outcome == pins::Outcome::kUnknownPin) return send_error(r, 404, "unknown_pin");
  if (outcome == pins::Outcome::kPaused) return send_error(r, 409, "node_paused");
  if (outcome == pins::Outcome::kRefused) return send_error(r, 422, "invalid_command");
  return send_ok(r);
}

esp_err_t get_radars(httpd_req_t* r) {
  Who who;
  if (!require(r, who, false, false)) return ESP_OK;
  return send_json(r, 200, api::radars_json());
}

// A live 2D map of the three radars' targets, already placed on one shared plane (core/radar_calibration.hpp) and merged where two
// radars see the same person. The panel's own calibration fields already describe where each radar sits and points, so this only
// needs to push the moving part: the targets themselves, a few times a second.
// A client belongs to the server that accepted it (the plain one on port 80 or the HTTPS one on 443): its frames must go out through that
// same server, or they are refused and the map stays empty - which is what happened to every browser using the HTTPS address.
constexpr int kMaxMapClients = 4;
struct MapClient { int fd = -1; httpd_handle_t server = nullptr; std::string token; };   // `token`: the session that opened it, looked at again while it stays open
MapClient g_map_clients[kMaxMapClients];
std::mutex g_map_lock;

// ESP-IDF does not call a websocket URI's handler for the handshake GET (only for the frames that come after it), so the two moments of the
// handshake have their own callbacks: before the 101 the session is checked (without a valid one the socket is closed and no handshake
// is answered), and after it the browser is put on the list of those that are sent the map.
esp_err_t ws_pre_handshake(httpd_req_t* r) {
  if (store::users_empty() || !authenticate(r).ok) return ESP_FAIL;
  return ESP_OK;
}

esp_err_t ws_post_handshake(httpd_req_t* r) {
  const int fd = httpd_req_to_sockfd(r);
  std::lock_guard<std::mutex> guard(g_map_lock);
  // A browser that went away without a word leaves its place taken, and a socket number is soon given to somebody else: places whose
  // socket is no longer a live websocket of its server are freed, and when all are still in use the oldest one makes room.
  for (MapClient& slot : g_map_clients) {
    if (slot.fd >= 0 && (slot.fd == fd || httpd_ws_get_fd_info(slot.server, slot.fd) != HTTPD_WS_CLIENT_WEBSOCKET)) slot = MapClient{};
  }
  MapClient* free_slot = nullptr;
  for (MapClient& slot : g_map_clients) if (slot.fd < 0) { free_slot = &slot; break; }
  if (free_slot == nullptr) { for (int i = 1; i < kMaxMapClients; ++i) g_map_clients[i - 1] = g_map_clients[i]; free_slot = &g_map_clients[kMaxMapClients - 1]; }
  free_slot->fd = fd;
  free_slot->server = r->handle;
  free_slot->token = token_of(r);
  return ESP_OK;
}

// The browser never sends frames of its own; nothing to read.
esp_err_t ws_radar_map(httpd_req_t*) { return ESP_OK; }

void forget_map_client(httpd_handle_t server, int fd) {
  std::lock_guard<std::mutex> guard(g_map_lock);
  for (MapClient& slot : g_map_clients) if (slot.fd == fd && slot.server == server) slot = MapClient{};
}

struct MapSend { httpd_handle_t server; int fd; std::string* payload; };
void send_map_frame(void* raw) {
  std::unique_ptr<MapSend> job(static_cast<MapSend*>(raw));
  httpd_ws_frame_t frame{};
  frame.type = HTTPD_WS_TYPE_TEXT;
  frame.payload = reinterpret_cast<std::uint8_t*>(job->payload->data());
  frame.len = job->payload->size();
  if (httpd_ws_send_frame_async(job->server, job->fd, &frame) != ESP_OK) forget_map_client(job->server, job->fd);
  delete job->payload;
}

void radar_map_task(void*) {
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(200));
    bool any_client = false;
    {
      // A browser that signed out, or whose session ended (the account was removed, the password changed), is let go: the socket stayed open and kept receiving the map.
      std::lock_guard<std::mutex> guard(g_map_lock);
      std::lock_guard<std::mutex> sessions(g_lock);
      for (MapClient& client : g_map_clients) {
        if (client.fd < 0) continue;
        if (!g_sessions.alive(client.token, now_ms())) { httpd_sess_trigger_close(client.server, client.fd); client = MapClient{}; continue; }
        any_client = true;
      }
    }
    if (!any_client) continue;
    armor::Track tracks[armor::kMaximumTracks];
    std::size_t count = radar::collect_tracks(tracks);
    const std::unique_ptr<config::Settings> settings_held = settings_copy();
    const config::Settings& settings = *settings_held;
    armor::calibration::apply_all(tracks, count, settings.radars);
    count = armor::calibration::merge_overlap(tracks, count, settings.fusion_merge_mm);
    json::Writer w;
    w.begin_object().key("targets").begin_array();
    for (std::size_t i = 0; i < count; ++i) {
      w.begin_object().field("sensor_id", static_cast<int>(tracks[i].sensor_id)).field("track_id", static_cast<int>(tracks[i].track_id))
          .field("x_mm", static_cast<int>(tracks[i].x_mm)).field("y_mm", static_cast<int>(tracks[i].y_mm)).field("speed_mm_s", static_cast<int>(tracks[i].speed_mm_s))
          .field("movement", perimeter_rt::movement_of(tracks[i].sensor_id, tracks[i].track_id)).end_object();
    }
    w.end_array().end_object();
    std::lock_guard<std::mutex> guard(g_map_lock);
    for (const MapClient& client : g_map_clients) {
      if (client.fd < 0 || client.server == nullptr) continue;
      MapSend* job = new MapSend{client.server, client.fd, new std::string(w.str())};
      if (httpd_queue_work(client.server, send_map_frame, job) != ESP_OK) { delete job->payload; delete job; }
    }
  }
}

bool read_zones(const json::Value& in, ld2450cmd::ZoneFilter& filter) {
  const json::Value* zones = in.get("zones");
  if (zones == nullptr || !zones->is_object()) return false;
  const long long type = zones->integer_or("type", -1, 0, 2);
  if (type < 0) return false;
  filter.type = static_cast<std::uint16_t>(type);
  const json::Value* list = zones->get("list");
  if (list == nullptr || !list->is_array() || list->items.size() > 3) return false;
  for (std::size_t i = 0; i < list->items.size(); ++i) {
    const json::Value& item = list->items[i];
    const long long x1 = item.integer_or("x1", 100000, -10000, 10000), y1 = item.integer_or("y1", 100000, -10000, 10000), x2 = item.integer_or("x2", 100000, -10000, 10000), y2 = item.integer_or("y2", 100000, -10000, 10000);
    if (x1 == 100000 || y1 == 100000 || x2 == 100000 || y2 == 100000) return false;
    filter.zones[i] = {static_cast<std::int16_t>(x1), static_cast<std::int16_t>(y1), static_cast<std::int16_t>(x2), static_cast<std::int16_t>(y2)};
  }
  return true;
}

esp_err_t post_radar_command(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  json::Value in;
  if (!read_json(r, in)) return ESP_OK;
  const long long number = in.integer_or("radar", 0, 1, 3);
  if (number < 1) return send_error(r, 422, "invalid_radar");
  const std::string name = in.string_or("op", "");
  radar::Op op;
  ld2450cmd::ZoneFilter zones;
  bool has_zones = false;
  if (name == "read_info") op = radar::Op::kReadInfo;
  else if (name == "single") op = radar::Op::kSingleTarget;
  else if (name == "multi") op = radar::Op::kMultiTarget;
  else if (name == "restart") op = radar::Op::kRestart;
  else if (name == "factory") op = radar::Op::kFactoryReset;
  else if (name == "bluetooth") op = radar::Op::kBluetooth;
  else if (name == "secure_bluetooth") op = radar::Op::kSecureBluetooth;
  else if (name == "set_zones") { op = radar::Op::kSetZones; has_zones = read_zones(in, zones); if (!has_zones) return send_error(r, 422, "invalid_zones"); }
  else return send_error(r, 422, "invalid_op");
  ESP_LOGI(kTag, "radar %lld: \"%s\" by \"%s\"", number, name.c_str(), who.user.c_str());
  const radar::CommandResult result = radar::run(static_cast<std::size_t>(number - 1), op, in.bool_or("flag", false), has_zones ? &zones : nullptr);
  json::Writer w;
  w.begin_object().field("ok", result.ok).field("error", result.error).field("firmware", result.firmware).field("firmware_known", result.firmware_known).field("mac", result.mac).field("bluetooth", result.bluetooth)
      .field("serial", result.serial).field("tracking_mode", result.tracking_mode).field("last_answer", result.last_answer_hex);
  if (result.has_zones) {
    w.key("zones").begin_object().field("type", static_cast<int>(result.zones.type)).key("list").begin_array();
    for (const ld2450cmd::Zone& zone : result.zones.zones) w.begin_object().field("x1", static_cast<int>(zone.x1)).field("y1", static_cast<int>(zone.y1)).field("x2", static_cast<int>(zone.x2)).field("y2", static_cast<int>(zone.y2)).end_object();
    w.end_array().end_object();
  }
  w.end_object();
  return send_json(r, 200, w.str());
}

const char* result_code(auth::Result result) {
  switch (result) {
    case auth::Result::kOk: return "ok";
    case auth::Result::kInvalidName: return "invalid_name";
    case auth::Result::kWeakPassword: return "weak_password";
    case auth::Result::kExists: return "exists";
    case auth::Result::kNotFound: return "not_found";
    case auth::Result::kTooMany: return "too_many_users";
    case auth::Result::kLastAdmin: return "last_admin";
    case auth::Result::kWrongPassword: return "wrong_password";
    case auth::Result::kStorage: return "storage";
  }
  return "error";
}

esp_err_t answer_user_result(httpd_req_t* r, auth::Result result) {
  if (result == auth::Result::kOk) return send_ok(r);
  return send_error(r, result == auth::Result::kStorage ? 500 : result == auth::Result::kNotFound ? 404 : (result == auth::Result::kExists || result == auth::Result::kLastAdmin) ? 409 : 422, result_code(result));
}

esp_err_t get_users(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, false)) return ESP_OK;
  return send_json(r, 200, store::users_json());
}

esp_err_t get_ble_pin(httpd_req_t* r) {
  // The PIN a phone is asked for when it pairs over Bluetooth (see ble_provision.cpp): shown to an administrator only, on demand.
  Who who;
  if (!require(r, who, true, false)) return ESP_OK;
  if (store::setup_code().empty()) return send_json(r, 200, "{\"pin\":null}");
  bool random_pin = false;
  random_pin = settings_copy()->ble_passkey == config::BlePasskeyMode::kRandomDisplay;
  const std::string fixed_pin = settings_copy()->ble_passkey == config::BlePasskeyMode::kFixed ? settings_copy()->ble_passkey_pin : std::string();
  if (random_pin) return send_json(r, 200, "{\"pin\":null,\"random\":true}");   // the PIN is made for each pairing and shown only on the node's console
  char pin[12];
  std::snprintf(pin, sizeof pin, "%06u", static_cast<unsigned>(auth::ble_effective_passkey(fixed_pin, store::setup_code())));
  return send_json(r, 200, std::string("{\"pin\":\"") + pin + "\"}");
}

esp_err_t post_user(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  json::Value in;
  if (!read_json(r, in)) return ESP_OK;
  const std::string role = in.string_or("role", "viewer");
  if (role != "admin" && role != "viewer") return send_error(r, 422, "invalid_role");
  return answer_user_result(r, store::user_add(in.string_or("name", ""), in.string_or("password", ""), role == "admin" ? auth::Role::kAdmin : auth::Role::kViewer));
}

esp_err_t put_user(httpd_req_t* r, const std::string& name) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  json::Value in;
  if (!read_json(r, in)) return ESP_OK;
  const std::string role = in.string_or("role", ""), password = in.string_or("password", "");
  // Everything is checked before anything is applied: a role is not changed and then the password refused.
  if (!role.empty() && role != "admin" && role != "viewer") return send_error(r, 422, "invalid_role");
  if (!password.empty() && !auth::valid_password(password)) return send_error(r, 422, "weak_password");
  if (!role.empty()) {
    const auth::Result result = store::user_set_role(name, role == "admin" ? auth::Role::kAdmin : auth::Role::kViewer);
    if (result != auth::Result::kOk) return answer_user_result(r, result);
  }
  if (!password.empty()) {
    const auth::Result result = store::user_set_password(name, password);
    if (result != auth::Result::kOk) return answer_user_result(r, result);
  }
  {
    std::lock_guard<std::mutex> guard(g_lock);
    g_sessions.end_user(name);   // a changed password or role ends that user's sessions
  }
  return send_ok(r);
}

esp_err_t delete_user(httpd_req_t* r, const std::string& name) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  const auth::Result result = store::user_remove(name);
  if (result == auth::Result::kOk) { std::lock_guard<std::mutex> guard(g_lock); g_sessions.end_user(name); }
  return answer_user_result(r, result);
}

// Anyone signed in may change their own password, with the current one.
esp_err_t put_account(httpd_req_t* r) {
  Who who;
  if (!require(r, who, false, true)) return ESP_OK;
  json::Value in;
  if (!read_json(r, in)) return ESP_OK;
  // The current password is a guess that a stolen session could repeat: wrong ones are counted for the person like those of a login.
  const std::uint32_t person = auth::user_key(who.user);
  bool blocked = false;
  {
    std::lock_guard<std::mutex> guard(g_lock);
    blocked = !g_user_throttle.allowed(person, now_ms());
  }
  if (blocked) return send_error(r, 429, "too_many_attempts");
  auth::Role role;
  if (!store::user_verify(who.user, in.string_or("current", ""), role)) {
    {
      std::lock_guard<std::mutex> guard(g_lock);
      g_user_throttle.failure(person, now_ms());
    }
    return send_error(r, 403, "wrong_password");
  }
  {
    std::lock_guard<std::mutex> guard(g_lock);
    g_user_throttle.success(person);
  }
  const auth::Result result = store::user_set_password(who.user, in.string_or("password", ""));
  if (result != auth::Result::kOk) return answer_user_result(r, result);
  {
    std::lock_guard<std::mutex> guard(g_lock);
    g_sessions.end_user(who.user);
  }
  return send_ok(r);
}

esp_err_t post_reboot(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  ESP_LOGI(kTag, "restart requested by \"%s\"", who.user.c_str());
  restart_after(1500);
  return send_ok(r);
}

// Reads a slot back and looks for the board marks of the image in it (image_board.hpp). A slot written before the marks existed has none.
image_board::Verdict slot_board_verdict(const esp_partition_t* slot) {
  image_board::Scanner scanner;
  static std::uint8_t piece[2048];
  for (std::size_t at = 0; at < slot->size; at += sizeof piece) {
    const std::size_t n = slot->size - at < sizeof piece ? slot->size - at : sizeof piece;
    if (esp_partition_read(slot, at, piece, n) != ESP_OK) break;
    scanner.feed(piece, n);
  }
  return scanner.verdict(board::kId);
}

// Boots the other firmware slot (ota_0 <-> ota_1): the way back to the version that ran before an update, or forward to the one just installed.
// The other slot must hold a firmware of this same node type, and setting it as the boot slot checks the whole image first.
esp_err_t post_ota_switch(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  if (!sensitive_gate(r, who)) return ESP_OK;
  if (!github_update::begin_manual_write()) return send_error(r, 409, "ota_busy");   // the slot is being written by an upload, an installation or a copy
  struct Release { ~Release() { github_update::end_manual_write(); } } release;
  if (github_update::on_probation()) return send_error(r, 409, "on_probation");   // the other slot is the way back
  const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
  esp_app_desc_t description{};
  if (other == nullptr || esp_ota_get_partition_description(other, &description) != ESP_OK) return send_error(r, 409, "slot_empty");
  if (std::strcmp(description.project_name, esp_app_get_description()->project_name) != 0) return send_error(r, 422, "wrong_firmware");
  {   // the other slot may hold the version that ran before (made before the marks existed), so only an image that names another board is refused here
    image_board::Policy slot_policy;
    slot_policy.check_board = settings_copy()->ota_check_board;
    slot_policy.require_mark = false;
    if (image_board::decide(slot_board_verdict(other), slot_policy) != image_board::Decision::kAccept) return send_error(r, 422, "wrong_board");
  }
  const std::string unproved = github_update::switch_refusal(board::kId);   // never an image that is not proved (core/slot_trust.hpp)
  if (!unproved.empty()) return send_error(r, 422, unproved.c_str());
  if (esp_ota_set_boot_partition(other) != ESP_OK) return send_error(r, 500, "ota_boot");
  ESP_LOGW(kTag, "boot slot changed to %s (firmware %s) by \"%s\"; restarting", other->label, description.version, who.user.c_str());
  json::Writer w;
  w.begin_object().field("ok", true).field("restart_required", true).field("slot", other->label).field("version", description.version).end_object();
  restart_after(1500);
  return send_json(r, 200, w.str());
}

esp_err_t get_ota_copy(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, false)) return ESP_OK;
  const github_update::CopyProgress p = github_update::copy_progress();
  json::Writer w;
  w.begin_object().field("state", p.state).field("done", static_cast<long long>(p.done)).field("total", static_cast<long long>(p.total)).field("error", p.error).field("version", p.version).end_object();
  return send_json(r, 200, w.str());
}

// Copies the firmware that runs into the other slot, so both hold the same version. Nothing is switched and the node does not restart.
esp_err_t post_ota_copy(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  if (!sensitive_gate(r, who)) return ESP_OK;
  if (github_update::on_probation()) return send_error(r, 409, "on_probation");
  if (!github_update::start_copy()) return send_error(r, 409, "ota_busy");
  ESP_LOGW(kTag, "copy of the running firmware to the other slot, started by \"%s\"", who.user.c_str());
  json::Writer w;
  w.begin_object().field("ok", true).field("started", true).end_object();
  return send_json(r, 200, w.str());
}

esp_err_t post_factory_reset(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  json::Value in;
  if (!read_json(r, in)) return ESP_OK;
  if (in.string_or("confirm", "") != "RESET") return send_error(r, 422, "confirm_required");
  ESP_LOGW(kTag, "factory reset requested by \"%s\"", who.user.c_str());
  if (!store::factory_reset()) return send_error(r, 500, "storage");
  restart_after(1500);
  return send_ok(r, true);
}

// The core dump of the last crash. ONLY an administrator who is logged in to this panel may read it, see it described or erase it: it holds the memory the node had when it crashed, which can
// include a secret. Nothing here is reachable without the session, and the dump is never written to the log.
esp_err_t get_coredump_info(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, false)) return ESP_OK;
  return send_json(r, 200, node_diag::core_info_json());
}

esp_err_t get_coredump(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, false)) return ESP_OK;
  ESP_LOGW(kTag, "the core dump is being downloaded by \"%s\"", who.user.c_str());
  return node_diag::send_core_dump(r);
}

esp_err_t post_coredump_erase(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  if (!node_diag::erase_core_dump()) return send_error(r, 404, "no_coredump");
  return send_ok(r);
}

esp_err_t get_log(httpd_req_t* r) {
  Who who;
  if (!require(r, who, false, false)) return ESP_OK;
  std::uint32_t from = 0;
  char query[48];
  if (httpd_req_get_url_query_str(r, query, sizeof query) == ESP_OK) {
    char value[16];
    if (httpd_query_key_value(query, "from", value, sizeof value) == ESP_OK) from = static_cast<std::uint32_t>(std::strtoul(value, nullptr, 10));
  }
  std::uint32_t next = 0;
  const std::string text = logbuf::read_from(from, next);
  json::Writer w;
  w.begin_object().field("next", static_cast<long long>(next)).field("text", text).end_object();
  return send_json(r, 200, w.str());
}

// The firmware update: the raw image as the body. The image is checked by the OTA machinery (its own hash) and by its project name
// before the boot partition changes; the new firmware must then come up and mark itself valid, or the boot loader goes back.
esp_err_t post_ota(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  if (!sensitive_gate(r, who)) return ESP_OK;
  const node_control::UploadGuard upload_guard;   // the node does not restart, pause or go to standby in the middle of an upload
  const std::size_t total = r->content_len;
  if (total < 100 * 1024 || total > kFirmwareSafetyCap) return send_error(r, 413, "bad_size");
  store::snapshot_settings(esp_app_get_description()->version);   // a copy of the settings, for the start to use if the new firmware cannot read them
  // One writer of the slot at a time: an installation from GitHub, a copy of the slot or another upload would write the same flash.
  if (!github_update::begin_manual_write()) return send_error(r, 409, "ota_busy");
  struct Release { ~Release() { github_update::end_manual_write(); } } release;
  const esp_partition_t* target = esp_ota_get_next_update_partition(nullptr);
  if (target == nullptr) return send_error(r, 500, "no_partition");
  if (total > target->size) return send_error(r, 413, "image_too_big_for_slot");   // the slot is the partition table's to size
  esp_ota_handle_t handle = 0;
  if (esp_ota_begin(target, total, &handle) != ESP_OK) return send_error(r, 500, "ota_begin");
  github_update::SlotWrite written(target);   // an upload that is cut or refused does not stay able to start
  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  mbedtls_sha256_starts(&sha, 0);
  image_board::Scanner board_scanner;   // the mark of the board the image was built for, found while it arrives
  std::vector<std::uint8_t> chunk_buffer(2048);   // of its own: the two servers (80 and 443) run in different tasks
  std::uint8_t* const chunk = chunk_buffer.data();
  std::size_t got = 0;
  bool first = true;
  bodyguard::BodyClock pace(esp_timer_get_time(), bodyguard::upload_total_us(total));   // a byte every few seconds does not hold the thread: 60 s and at least 2 KB/s on average
  while (got < total) {
    if (pace.over(esp_timer_get_time())) { esp_ota_abort(handle); mbedtls_sha256_free(&sha); return send_error(r, 408, "upload_stalled"); }
    const int n = httpd_req_recv(r, reinterpret_cast<char*>(chunk), chunk_buffer.size() < total - got ? chunk_buffer.size() : total - got);
    if (n == HTTPD_SOCK_ERR_TIMEOUT) { if (pace.stalled(esp_timer_get_time())) { esp_ota_abort(handle); mbedtls_sha256_free(&sha); return send_error(r, 408, "upload_stalled"); } continue; }
    pace.got_data(esp_timer_get_time());
    if (n <= 0) { esp_ota_abort(handle); mbedtls_sha256_free(&sha); return send_error(r, 400, "upload_interrupted"); }
    if (first) {
      first = false;
      if (chunk[0] != 0xE9) { esp_ota_abort(handle); mbedtls_sha256_free(&sha); return send_error(r, 422, "not_firmware"); }   // the magic byte of an ESP32 image
    }
    if (esp_ota_write(handle, chunk, static_cast<std::size_t>(n)) != ESP_OK) { esp_ota_abort(handle); mbedtls_sha256_free(&sha); return send_error(r, 500, "ota_write"); }
    mbedtls_sha256_update(&sha, chunk, static_cast<std::size_t>(n));
    board_scanner.feed(chunk, static_cast<std::size_t>(n));
    got += static_cast<std::size_t>(n);
  }
  std::uint8_t digest[32];
  mbedtls_sha256_finish(&sha, digest);
  mbedtls_sha256_free(&sha);
  if (esp_ota_end(handle) != ESP_OK) return send_error(r, 422, "image_invalid");
  esp_app_desc_t description{};
  if (esp_ota_get_partition_description(target, &description) != ESP_OK || std::strcmp(description.project_name, esp_app_get_description()->project_name) != 0) return send_error(r, 422, "wrong_firmware");
  {   // both boards run this project: the image must also be the one built for THIS board (security.ota_check_board and security.ota_require_board_mark)
    const std::unique_ptr<config::Settings> board_settings_held = settings_copy();
    const config::Settings& board_settings = *board_settings_held;
    image_board::Policy board_policy;
    board_policy.check_board = board_settings.ota_check_board;
    board_policy.require_mark = board_settings.ota_require_board_mark;
    const image_board::Decision board_decision = image_board::decide(board_scanner.verdict(board::kId), board_policy);
    if (board_decision != image_board::Decision::kAccept) {
      ESP_LOGW(kTag, "firmware upload refused (%s) for the board %s", image_board::decision_code(board_decision), board::kId);
      if (board_decision == image_board::Decision::kWrongBoard) return send_error(r, 422, "wrong_board");
      return send_error(r, 422, "no_board_mark");
    }
    if (board_settings.ota_require_sig) {   // security.ota_require_sig: the manifest of this image, signed with the key of the releases, in the header X-Armor-Signature
      if (!fw_trust::manifest_signature_ok(description.project_name, board::kId, description.version, auth::to_hex(digest, sizeof digest), header(r, "X-Armor-Signature"))) {
        ESP_LOGW(kTag, "firmware upload refused: no valid signature of its manifest in X-Armor-Signature (security.ota_require_sig)");
        return send_error(r, 422, "bad_signature");
      }
    }
  }
  if (esp_ota_set_boot_partition(target) != ESP_OK) return send_error(r, 500, "ota_boot");
  written.accept(auth::to_hex(digest, sizeof digest), header(r, "X-Armor-Signature"));
  ESP_LOGW(kTag, "firmware %s (%u bytes) installed in %s by \"%s\"; restarting", description.version, static_cast<unsigned>(total), target->label, who.user.c_str());
  json::Writer w;
  w.begin_object().field("ok", true).field("restart_required", true).field("version", description.version).field("bytes", static_cast<long long>(total)).field("sha256", auth::to_hex(digest, sizeof digest)).end_object();
  restart_after(2000);
  return send_json(r, 200, w.str());
}

// Setting the time by hand (the browser sends its own clock), for a node with no time server. Admins only.
esp_err_t post_time(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  json::Value in;
  if (!read_json(r, in)) return ESP_OK;
  const long long seconds = in.integer_or("epoch", -1, 0, 4102444800LL);
  if (seconds < 0 || !clocksync::set_unix(seconds)) return send_error(r, 422, "invalid_time");
  ESP_LOGI(kTag, "clock set by \"%s\"", who.user.c_str());
  return send_ok(r);
}

// The GitHub counterpart of post_ota(): checking for a release, and installing it, next to (never instead of) the manual upload above.
std::atomic<bool> g_ota_restart_scheduled{false};   // read by the timer that watches the installation and written by the handlers

// The restart after an installation from GitHub used to be scheduled only when the panel asked how far it was: with the browser closed the new image was set to boot and the node went
// on with the old one until the next restart of any kind (a power cut) switched it, unannounced. Now a timer of its own watches the installation and restarts the node when it is done.
void watch_install(void*) {
  const github_update::Progress p = github_update::progress();
  if (p.state == "done" && !g_ota_restart_scheduled) { g_ota_restart_scheduled = true; restart_after(2500); }
}
void start_install_watch() {
  static std::mutex watch_lock;
  std::lock_guard<std::mutex> guard(watch_lock);
  static esp_timer_handle_t timer = nullptr;
  if (timer == nullptr) {
    esp_timer_create_args_t args{};
    args.callback = &watch_install;
    args.name = "ota-watch";
    if (esp_timer_create(&args, &timer) != ESP_OK) return;
  }
  esp_timer_stop(timer);
  esp_timer_start_periodic(timer, 1000000ULL);   // it keeps looking: a new installation starts it again, and a restart ends it
}

// The look for a newer release runs in a task of its own (a TLS request to GitHub takes seconds and the web server has one thread): POST starts it, GET says how it stands.
esp_err_t post_ota_check(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  if (!github_update::start_check(board::kId)) return send_error(r, 409, "ota_busy");
  json::Writer w;
  w.begin_object().field("ok", true).field("started", true).end_object();
  return send_json(r, 200, w.str());
}

esp_err_t get_ota_check(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, false)) return ESP_OK;
  const github_update::CheckProgress progress = github_update::check_progress();
  json::Writer w;
  w.begin_object().field("state", progress.state).field("ok", progress.state == "done");
  if (progress.state == "done") w.field("current_version", esp_app_get_description()->version).field("latest_version", progress.result.latest_version).field("update_available", progress.result.update_available);
  else if (progress.state == "failed") w.field("error", progress.result.error);
  w.end_object();
  return send_json(r, 200, w.str());
}

// The question to the server's store of firmware packages ("is there a version newer than mine?"): POST starts it, in a task of its own, only when somebody presses the button of the panel (never on
// a timer, and nothing is installed from the answer); GET says how it stands. The token the question carries is never given back: the answer holds only the notice.
esp_err_t post_store_check(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  const std::unique_ptr<config::Settings> s_held = settings_copy();
  const config::Settings& s = *s_held;
  const store_client::Started started = store_client::ask(s.firmware_store, s.mqtt.ca_pem, std::string(), board::kId, s.node_id);
  if (started == store_client::Started::kBusy) return send_error(r, 409, "store_busy");
  ESP_LOGI(kTag, "the store of firmware packages was asked about, started by \"%s\" (%s)", who.user.c_str(), started == store_client::Started::kStarted ? "asking" : "not asked: the settings do not allow it");
  json::Writer w;
  w.begin_object().field("ok", true).field("started", started == store_client::Started::kStarted).end_object();
  return send_json(r, 200, w.str());
}

esp_err_t get_store_check(httpd_req_t* r) {
  Who who;
  if (!require(r, who, false, false)) return ESP_OK;
  return send_json(r, 200, store_client::notice_json());
}

// The install runs in a task of its own (the download takes a while): this only starts it and the panel asks how far it is.
esp_err_t post_ota_install(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  // The task looks for the newest release and installs it: the request is answered at once.
  if (!github_update::start_latest(board::kId)) return send_error(r, 409, "ota_busy");
  ESP_LOGW(kTag, "installing the newest firmware from GitHub, started by \"%s\"", who.user.c_str());
  g_ota_restart_scheduled = false;
  start_install_watch();
  json::Writer w;
  w.begin_object().field("ok", true).field("started", true).end_object();
  return send_json(r, 200, w.str());
}

esp_err_t get_ota_progress(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, false)) return ESP_OK;
  const github_update::Progress p = github_update::progress();
  // Once the new image is set to boot the node restarts, a moment after the panel has been told.
  if (p.state == "done" && !g_ota_restart_scheduled) { g_ota_restart_scheduled = true; restart_after(2500); }
  json::Writer w;
  w.begin_object().field("state", p.state).field("got", static_cast<long long>(p.got)).field("total", static_cast<long long>(p.total));
  if (!p.error.empty()) w.field("error", p.error);
  if (!p.version.empty()) w.field("version", p.version);
  w.end_object();
  return send_json(r, 200, w.str());
}

// ---- the perimeter engine ------------------------------------------------------------------------------------------------------------------

esp_err_t get_perimeter(httpd_req_t* r) {
  Who who;
  if (!require(r, who, false, false)) return ESP_OK;
  return send_json(r, 200, perimeter_rt::state_json());
}

// Switches a zone on or off (an exclusion zone for a window that is open, a detection zone for a gate) or lets go of a zone that holds a target until it is seen leaving.
esp_err_t post_perimeter_zone(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  json::Value in;
  if (!read_json(r, in)) return ESP_OK;
  const zonecontrol::Order order = zonecontrol::parse(in.string_or("order", ""));
  if (order == zonecontrol::Order::kNone) return send_error(r, 422, "invalid_command");
  if (!perimeter_rt::zone_order(in.string_or("name", ""), order)) return send_error(r, 404, "unknown_zone");
  ESP_LOGI(kTag, "zone \"%s\": order \"%s\" by \"%s\"", in.string_or("name", "").c_str(), in.string_or("order", "").c_str(), who.user.c_str());
  return send_ok(r);
}

esp_err_t post_perimeter_armed(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  json::Value in;
  if (!read_json(r, in)) return ESP_OK;
  const json::Value* armed = in.get("armed");
  if (armed == nullptr || !armed->is_bool()) return send_error(r, 422, "invalid_command");
  perimeter_rt::set_armed(armed->boolean);
  ESP_LOGI(kTag, "perimeter %s by \"%s\"", armed->boolean ? "armed" : "disarmed", who.user.c_str());
  return send_ok(r);
}

// A run that learns where the static reflectors are (the area must be empty) and then suggests exclusion zones for them.
esp_err_t post_perimeter_learn(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  json::Value in;
  if (!read_json(r, in)) return ESP_OK;
  const std::string action = in.string_or("action", "");
  if (action == "start") perimeter_rt::learn_start(static_cast<unsigned>(in.integer_or("seconds", 180, 30, 1800)));
  else if (action == "stop") perimeter_rt::learn_stop();
  else return send_error(r, 422, "invalid_op");
  ESP_LOGI(kTag, "reflector learning \"%s\" by \"%s\"", action.c_str(), who.user.c_str());
  return send_ok(r);
}

// The assisted alignment of a radar: the installer stands on a marked point, the radar reads where it sees them, and the heading and offset to write into its settings come out.
esp_err_t post_perimeter_align(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  json::Value in;
  if (!read_json(r, in)) return ESP_OK;
  const std::string action = in.string_or("action", "");
  if (action == "begin") {
    const long long sensor = in.integer_or("sensor", 1, 1, 3);
    const long long x = in.integer_or("x_mm", 0, -20000, 20000), y = in.integer_or("y_mm", 0, -20000, 20000);
    if (!perimeter_rt::align_begin(static_cast<unsigned>(sensor), static_cast<double>(x), static_cast<double>(y))) return send_error(r, 409, "align_busy");
  } else if (action == "finish") {
    if (!perimeter_rt::align_finish()) return send_error(r, 409, "align_few");
  } else if (action == "reset") {
    perimeter_rt::align_reset();
  } else {
    return send_error(r, 422, "invalid_op");
  }
  ESP_LOGI(kTag, "radar alignment \"%s\" by \"%s\"", action.c_str(), who.user.c_str());
  return send_ok(r);
}

// The capture of the radar frames (off by default, see the setting capture.enabled): what is kept, and the frames as the text tools/frames_to_fixture.py reads. Only an administrator.
esp_err_t get_capture(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, false)) return ESP_OK;
  return send_json(r, 200, radar::capture_json());
}

esp_err_t get_capture_frames(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, false)) return ESP_OK;
  const std::string text = radar::capture_text();
  security_headers(r);
  httpd_resp_set_status(r, status_line(200));
  httpd_resp_set_type(r, "text/plain; charset=utf-8");
  httpd_resp_set_hdr(r, "Content-Disposition", "attachment; filename=\"radar_frames.log\"");
  return httpd_resp_send(r, text.c_str(), static_cast<ssize_t>(text.size()));
}

esp_err_t post_capture_clear(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  radar::capture_clear();
  return send_ok(r);
}

// ---- the transparent serial bridge ---------------------------------------------------------------------------------------------------------

long long query_number(httpd_req_t* r, const char* key, long long fallback, long long lowest, long long highest) {
  char query[96];
  if (httpd_req_get_url_query_str(r, query, sizeof query) != ESP_OK) return fallback;
  char value[16];
  if (httpd_query_key_value(query, key, value, sizeof value) != ESP_OK) return fallback;
  char* end = nullptr;
  const long long number = std::strtoll(value, &end, 10);
  return end == value || *end != '\0' || number < lowest || number > highest ? fallback : number;
}

int bridge_status_code(const std::string& error) {
  if (error == "bridge_bad_token") return 403;
  if (error == "bridge_too_big") return 413;
  if (error == "bridge_too_fast") return 429;
  if (error == "bridge_busy" || error == "bridge_no_session" || error == "bridge_expired" || error == "bridge_unavailable") return 409;
  return 422;
}

esp_err_t get_bridge(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, false)) return ESP_OK;
  const sensor_bridge::Status s = sensor_bridge::status();
  json::Writer w;
  w.begin_object().field("active", s.active).field("sensor", s.sensor).field("baud", static_cast<long long>(s.baud)).field("seconds_left", static_cast<long long>(s.seconds_left)).field("by", s.by)
      .field("to_sensor", static_cast<long long>(s.to_sensor)).field("from_sensor", static_cast<long long>(s.from_sensor)).end_object();
  return send_json(r, 200, w.str());
}

esp_err_t post_bridge_open(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  json::Value in;
  if (!read_json(r, in)) return ESP_OK;
  const sensor_bridge::Opened opened = sensor_bridge::open(static_cast<std::size_t>(in.integer_or("sensor", 0, 0, 3)), static_cast<std::uint32_t>(in.integer_or("baud", 0, 0, 921600)),
                                                           static_cast<unsigned>(in.integer_or("minutes", 0, 0, 1000)), who.user);
  if (!opened.ok) return send_error(r, bridge_status_code(opened.error), opened.error.c_str());
  json::Writer w;
  w.begin_object().field("ok", true).field("token", opened.token).field("sensor", opened.sensor).field("baud", static_cast<long long>(opened.baud)).field("minutes", static_cast<long long>(opened.minutes)).end_object();
  return send_json(r, 200, w.str());
}

esp_err_t post_bridge_close(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  if (!sensor_bridge::close(who.user)) return send_error(r, 409, "bridge_no_session");
  return send_ok(r);
}

// One exchange: the body is what the tool writes to the sensor (up to 512 bytes), the answer is what the sensor sent (up to `read` bytes, waiting up to `wait` ms for the first one).
esp_err_t post_bridge_io(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  std::string body;
  if (!read_body(r, body, bridge::kMaxWrite)) return send_error(r, 413, "bridge_too_big");
  const std::size_t want = static_cast<std::size_t>(query_number(r, "read", 0, 0, static_cast<long long>(bridge::kMaxRead) + 1));
  const unsigned wait = static_cast<unsigned>(query_number(r, "wait", 20, 0, 500));
  const sensor_bridge::Exchanged x = sensor_bridge::io(header(r, "X-Bridge-Token"), reinterpret_cast<const std::uint8_t*>(body.data()), body.size(), want, wait);
  if (!x.ok) return send_error(r, bridge_status_code(x.error), x.error.c_str());
  security_headers(r);
  httpd_resp_set_status(r, status_line(200));
  httpd_resp_set_type(r, "application/octet-stream");
  return httpd_resp_send(r, x.bytes.data(), static_cast<ssize_t>(x.bytes.size()));
}

// ---- the whole configuration as a file --------------------------------------------------------------------------------------------------------

esp_err_t post_config_import(httpd_req_t* r) {
  Who who;
  if (!require(r, who, true, true)) return ESP_OK;
  const bool dry_run = query_number(r, "dry", 0, 0, 1) == 1;
  // A file replaces every setting, the protections and the key of the orders among them: loading it needs the same lock as switching one off. Only checking it does not.
  if (!dry_run && !sensitive_gate(r, who)) return ESP_OK;
  std::string body;
  if (!read_body(r, body, config::kMaxImportBytes)) return send_error(r, 413, "too_large");
  config::Problems problems;
  bool restart_required = false;
  const api::ImportResult result = api::import_config(body, dry_run, problems, restart_required, [r](const config::Settings& next) {
    return !adminsrc::allowed(source_of(r), next.admin_sources) && !gatewayrescue::admits_source(source_of(r));
  });
  // a list of networks that would shut out the person who is importing is refused
  if (result == api::ImportResult::kWouldLockOut) return send_error(r, 422, "would_lock_out");
  if (result == api::ImportResult::kInvalid) {
    json::Writer w;
    w.begin_object().field("error", "invalid").key("problems").raw(api::problems_json(problems)).end_object();
    return send_json(r, 422, w.str());
  }
  if (result == api::ImportResult::kStorage) return send_error(r, 500, "storage");
  ESP_LOGW(kTag, "configuration file %s by \"%s\"", dry_run ? "checked" : "loaded", who.user.c_str());
  json::Writer w;
  w.begin_object().field("ok", true).field("applied", !dry_run).field("restart_required", restart_required).end_object();
  return send_json(r, 200, w.str());
}

// ---- the metrics --------------------------------------------------------------------------------------------------------------------------------

// A Prometheus scraper has no session cookie: it may present an administrator's name and password with HTTP Basic (over HTTPS), counted by the same limits as a login.
bool basic_administrator(httpd_req_t* r) {
  const std::string value = header(r, "Authorization");
  if (value.compare(0, 6, "Basic ") != 0 || value.size() > 6 + 200) return false;
  unsigned char decoded[160];
  std::size_t length = 0;
  const std::string encoded = value.substr(6);
  if (mbedtls_base64_decode(decoded, sizeof decoded - 1, &length, reinterpret_cast<const unsigned char*>(encoded.data()), encoded.size()) != 0) return false;
  const std::string pair(reinterpret_cast<const char*>(decoded), length);
  const std::size_t colon = pair.find(':');
  if (colon == std::string::npos) return false;
  const std::uint32_t source = source_of(r);
  const std::string person = pair.substr(0, colon);
  const std::uint32_t person_key = auth::user_key(person);
  {
    std::lock_guard<std::mutex> guard(g_lock);
    g_throttle.set_minute_limit(login_limit());
    if (!g_throttle.allowed(source, now_ms()) || !g_throttle.minute_allowed(now_ms()) || !g_user_throttle.allowed(person_key, now_ms())) return false;
  }
  auth::Role role = auth::Role::kViewer;
  const bool ok = store::user_verify(person, pair.substr(colon + 1), role) && role == auth::Role::kAdmin;
  std::lock_guard<std::mutex> guard(g_lock);
  if (ok) { g_throttle.success(source); g_user_throttle.success(person_key); } else { g_throttle.failure(source, now_ms()); g_throttle.minute_failure(now_ms()); g_user_throttle.failure(person_key, now_ms()); }
  return ok;
}

esp_err_t get_metrics(httpd_req_t* r) {
  if (store::users_empty()) return send_error(r, 403, "setup_required");
  if (!adminsrc::allowed(source_of(r), settings_copy()->admin_sources)) return send_error(r, 403, "outside_network");
  const Who who = authenticate(r);
  // With web.metrics_basic_over_http off, a name and password are taken only on the HTTPS port (the cookie of a session works on both)
  const bool basic_allowed = is_tls(r) || settings_copy()->metrics_basic_over_http;
  if (!(who.ok && who.role == auth::Role::kAdmin) && !(basic_allowed && basic_administrator(r))) {
    httpd_resp_set_hdr(r, "WWW-Authenticate", "Basic realm=\"armor\"");
    return send_error(r, 401, "unauthorized");
  }
  const std::string text = metrics_page::text();
  security_headers(r);
  httpd_resp_set_status(r, status_line(200));
  httpd_resp_set_type(r, "text/plain; version=0.0.4; charset=utf-8");
  return httpd_resp_send(r, text.c_str(), static_cast<ssize_t>(text.size()));
}

// ---- dispatch -----------------------------------------------------------------------------------------------------------------------

esp_err_t api_handler(httpd_req_t* r) {
  const std::string uri = r->uri;
  const std::string path = uri.substr(0, uri.find('?'));
  const std::string prefix = "/api/v1/";
  if (path.compare(0, prefix.size(), prefix) != 0) return send_error(r, 404, "not_found");
  const std::string route = path.substr(prefix.size());
  const int method = r->method;
  // The panel is for the house (or a VPN into it): a request from another network is refused, except the public look at the node's identity. A port opened by mistake on the router
  // therefore does not let the Internet try passwords here.
  if (!(method == HTTP_GET && route == "session") && !adminsrc::allowed(source_of(r), settings_copy()->admin_sources) && !gatewayrescue::admits_source(source_of(r))) return send_error(r, 403, "outside_network");
  if (method == HTTP_GET) {
    if (route == "session") return get_session(r);
    if (route == "ota/progress") return get_ota_progress(r);
    if (route == "ota/copy") return get_ota_copy(r);
    if (route == "status") return get_status(r);
    if (route == "wifi/scan") return get_wifi_scan(r);
    if (route == "config") return get_config(r);
    if (route == "config/export") return get_config_export(r);
    if (route == "pins") return get_pins(r);
    if (route == "radars") return get_radars(r);
    if (route == "perimeter") return get_perimeter(r);
    if (route == "bridge") return get_bridge(r);
    if (route == "users") return get_users(r);
    if (route == "ble-pin") return get_ble_pin(r);
    if (route == "log") return get_log(r);
    if (route == "capture") return get_capture(r);
    if (route == "capture/frames") return get_capture_frames(r);
    if (route == "coredump") return get_coredump(r);
    if (route == "coredump/info") return get_coredump_info(r);
    if (route == "ota/check") return get_ota_check(r);
    if (route == "store/check") return get_store_check(r);
  } else if (method == HTTP_POST) {
    if (route == "setup") return post_setup(r);
    if (route == "login") return post_login(r);
    if (route == "logout") return post_logout(r);
    if (route == "pins/command") return post_pin_command(r);
    if (route == "radars/command") return post_radar_command(r);
    if (route == "perimeter/zone") return post_perimeter_zone(r);
    if (route == "perimeter/armed") return post_perimeter_armed(r);
    if (route == "perimeter/learn") return post_perimeter_learn(r);
    if (route == "perimeter/align") return post_perimeter_align(r);
    if (route == "capture/clear") return post_capture_clear(r);
    if (route == "bridge/open") return post_bridge_open(r);
    if (route == "bridge/close") return post_bridge_close(r);
    if (route == "bridge/io") return post_bridge_io(r);
    if (route == "config/import") return post_config_import(r);
    if (route == "users") return post_user(r);
    if (route == "reboot") return post_reboot(r);
    if (route == "factory-reset") return post_factory_reset(r);
    if (route == "ota") return post_ota(r);
    if (route == "coredump/erase") return post_coredump_erase(r);
    if (route == "ota/switch") return post_ota_switch(r);
    if (route == "ota/copy") return post_ota_copy(r);
    if (route == "ota/install") return post_ota_install(r);
    if (route == "ota/check") return post_ota_check(r);
    if (route == "store/check") return post_store_check(r);
    if (route == "time") return post_time(r);
  } else if (method == HTTP_PUT) {
    if (route == "config") return put_config(r);
    if (route == "account") return put_account(r);
    if (route.compare(0, 6, "users/") == 0) return put_user(r, route.substr(6));
  } else if (method == HTTP_DELETE) {
    if (route.compare(0, 6, "users/") == 0) return delete_user(r, route.substr(6));
  }
  return send_error(r, 404, "not_found");
}


// A request that does not end is said (req_watch.hpp).
esp_err_t watched_api_handler(httpd_req_t* r) { return finish_body(r, reqwatch::run(r, is_tls(r), api_handler)); }
esp_err_t page_answer(httpd_req_t* r) {
  const std::string uri = r->uri;
  if (uri == "/app.js") return send_asset(r, app_js_gz_start, app_js_gz_end, "text/javascript");
  if (uri == "/style.css") return send_asset(r, style_css_gz_start, style_css_gz_end, "text/css");
  return send_asset(r, index_html_gz_start, index_html_gz_end, "text/html");
}

// In https mode the plain-HTTP port only sends the browser to the same address over HTTPS.
esp_err_t redirect_answer(httpd_req_t* r) {
  const std::string location = webpolicy::redirect_location(header(r, "Host"), r->uri);
  if (location.empty()) return send_error(r, 400, "bad_host");
  httpd_resp_set_status(r, "308 Permanent Redirect");
  httpd_resp_set_hdr(r, "Location", location.c_str());
  httpd_resp_set_hdr(r, "Cache-Control", "no-store");
  return httpd_resp_send(r, nullptr, 0);
}

esp_err_t page_handler(httpd_req_t* r) { return finish_body(r, page_answer(r)); }
esp_err_t redirect_handler(httpd_req_t* r) { return finish_body(r, redirect_answer(r)); }

void register_handlers(httpd_handle_t server, bool redirect_only) {
  const httpd_method_t methods[] = {HTTP_GET, HTTP_POST, HTTP_PUT, HTTP_DELETE};
  if (redirect_only) {
    for (httpd_method_t method : methods) {
      httpd_uri_t any{};
      any.uri = "/*";
      any.method = method;
      any.handler = redirect_handler;
      httpd_register_uri_handler(server, &any);
    }
    return;
  }
  for (httpd_method_t method : methods) {
    httpd_uri_t api{};
    api.uri = "/api/*";
    api.method = method;
    api.handler = watched_api_handler;
    httpd_register_uri_handler(server, &api);
  }
  httpd_uri_t metrics{};
  metrics.uri = "/metrics";
  metrics.method = HTTP_GET;
  metrics.handler = get_metrics;
  httpd_register_uri_handler(server, &metrics);
  for (const char* path : {"/", "/app.js", "/style.css"}) {
    httpd_uri_t page{};
    page.uri = path;
    page.method = HTTP_GET;
    page.handler = page_handler;
    httpd_register_uri_handler(server, &page);
  }
  httpd_uri_t ws{};
  ws.uri = "/ws/radar-map";
  ws.method = HTTP_GET;
  ws.handler = ws_radar_map;
  ws.is_websocket = true;
  ws.ws_pre_handshake_cb = ws_pre_handshake;
  ws.ws_post_handshake_cb = ws_post_handshake;
  httpd_register_uri_handler(server, &ws);
}

void restart_now(void*) { network::disconnect_before_restart(); esp_restart(); }
}  // namespace

void restart_after(unsigned delay_ms) {
  static std::mutex timer_lock;   // two handlers may ask at once: the timer is made once and started by one of them at a time
  std::lock_guard<std::mutex> guard(timer_lock);
  static esp_timer_handle_t timer = nullptr;
  if (timer == nullptr) {
    esp_timer_create_args_t args{};
    args.callback = &restart_now;
    args.name = "restart";
    if (esp_timer_create(&args, &timer) != ESP_OK) { esp_restart(); return; }
  }
  esp_timer_stop(timer);
  esp_timer_start_once(timer, static_cast<std::uint64_t>(delay_ms) * 1000ULL);
}

TlsStatus tls_status() {
  TlsStatus s;
  s.mode = to_text(g_started_with.web);
  s.running = g_tls_server != nullptr;
  s.fingerprint = g_material.sha256;
  return s;
}

bool start(const config::Settings& settings) {
  g_started_with = settings;
  reqwatch::start();
  const bool tls_wanted = webpolicy::serves_https(settings.web);
  const bool redirect = webpolicy::http_redirects(settings.web);
  bool tls_ok = false;
  if (tls_wanted) {
    // The certificate is made the first time (a second or two) and kept; without one the node falls back to plain HTTP rather than lose its panel.
    if (tlscert::load_or_create(settings.node_id, g_material)) {
      httpd_ssl_config_t ssl = HTTPD_SSL_CONFIG_DEFAULT();
      ssl.httpd.stack_size = 18432;   // as the solar node: its TLS login overflowed 12288 on a board once the settings grew
      ssl.httpd.max_uri_handlers = 12;
      ssl.httpd.max_open_sockets = 4;
      ssl.httpd.lru_purge_enable = true;
      ssl.httpd.open_fn = nodeguard::https_open_gate;   // no new connection while the internal memory is short (the guard)
      ssl.httpd.recv_wait_timeout = 10;
      ssl.httpd.send_wait_timeout = 10;
      ssl.httpd.ctrl_port = 32769;   // the plain server keeps the default control port
      ssl.httpd.uri_match_fn = httpd_uri_match_wildcard;
      ssl.servercert = reinterpret_cast<const uint8_t*>(g_material.certificate_pem.data());
      ssl.servercert_len = g_material.certificate_pem.size();
      ssl.prvtkey_pem = reinterpret_cast<const uint8_t*>(g_material.key_pem.data());
      ssl.prvtkey_len = g_material.key_pem.size();
      if (httpd_ssl_start(&g_tls_server, &ssl) == ESP_OK) {
        register_handlers(g_tls_server, false);
        tls_ok = true;
        ESP_LOGI(kTag, "the panel is also on port 443 (HTTPS), certificate SHA-256 %s", g_material.sha256.c_str());
      } else {
        g_tls_server = nullptr;
        ESP_LOGE(kTag, "the HTTPS server could not be started: the panel stays on plain HTTP");
      }
    }
  }
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.stack_size = 16384;   // as the solar node: 10240 overflowed on a board once the settings grew
  config.max_uri_handlers = 12;
  config.max_open_sockets = 4;
  config.lru_purge_enable = true;
  config.open_fn = nodeguard::http_open_gate;   // no new connection while the internal memory is short (the guard)
  config.recv_wait_timeout = 10;
  config.send_wait_timeout = 10;
  config.uri_match_fn = httpd_uri_match_wildcard;
  if (httpd_start(&g_server, &config) != ESP_OK) { ESP_LOGE(kTag, "the web server could not be started"); return tls_ok; }
  register_handlers(g_server, redirect && tls_ok);   // never a redirect to a server that is not there
  ESP_LOGI(kTag, "the panel is on port 80%s", redirect && tls_ok ? " (it sends the browser to HTTPS)" : "");
  static bool map_task_started = false;
  if (!map_task_started) { memory::start_task(radar_map_task, "radar-map", 6144, nullptr, 2); map_task_started = true;   /* builds the map from the tracks and queues it to the server: no flash, so its stack is in the external RAM */ }
  return true;
}

}  // namespace armor::web
