// ARMOR-NODE-RADAR - the node's link to the broker: the clock, the health message, the radar telemetry and the mapped pins' topics.
// Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>. GPL-3.0-or-later.
//
// What it does, as before: it publishes an "online" health message every heartbeat, with an MQTT last will that says "offline", and
// telemetry at most five times a second once the network, the clock, an ambient-light value and at least one radar that is really
// reporting are all there. It never publishes an empty "all clear" from radars that are silent.
#include "mqtt_link.hpp"

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>
#include <ctime>
#include <cerrno>
extern "C" {
#include <fcntl.h>
#include <sys/time.h>
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mqtt_client.h"
}
#include "contract_version.hpp"
#include "core/broker_uri.hpp"
#include "core/gpio_logic.hpp"
#include "core/link_watch.hpp"
#include "core/mqtt_tls.hpp"
#include "node_guard.hpp"
#include "node_health.hpp"
#include "psram_mem.hpp"
#include "node_store.hpp"
#include "esp_app_desc.h"
#include "core/radar_calibration.hpp"
#include "core/telemetry_json.hpp"
#include "core/zone_control.hpp"
#include "gpio_manager.hpp"
#include "light_sensor.hpp"
#include "network.hpp"
#include "node_control.hpp"
#include "perimeter_rt.hpp"
#include "radar_manager.hpp"

namespace armor::mqtt_link {
namespace {
constexpr char kTag[] = "armor-mqtt";

config::Settings g_settings;
esp_mqtt_client_handle_t g_client = nullptr;
// The client is replaced when the node moves to another saved broker, while other tasks publish: every use of it, and its replacement, go through this lock. The old client is stopped
// AFTER it has been taken out under the lock, never inside it: stopping waits for the client's own task, which may be waiting for this lock in one of its callbacks.
std::mutex g_client_lock;
std::atomic<bool> g_connected{false};
std::atomic<bool> g_enabled{false};
std::atomic<std::uint32_t> g_published{0};
std::atomic<std::uint32_t> g_dropped{0};   // messages that were not handed to the client (the queue was full, or the link was down)
std::atomic<int> g_withheld{0};   // 0 nothing, 1 light, 2 radars

struct Subscription {
  std::string topic;
  MessageHandler on_message;
};
std::vector<Subscription> g_subscriptions;   // filled before start(), read-only afterwards

// Which saved broker the node is trying (0: the one above, 1..: settings.mqtt.backup[index-1]). A watchdog task switches to the
// next one, the same way main/network.cpp does for Wi-Fi, after the connection has stayed down for a while; it never touches a
// broker that is still working.
int g_broker_index = 0;

// The node's own health topic (armor/node/<id>/health), which carries its presence, its last will and its birth. Written once by the link task before the client starts.
char g_health_topic[96];

// Hands one message to the client, if there is one; a negative number says it was not accepted.
int client_publish(const char* topic, const char* data, int length, int qos, int retain = 0) {
  std::lock_guard<std::mutex> guard(g_client_lock);
  const int accepted = g_client == nullptr ? -1 : esp_mqtt_client_publish(g_client, topic, data, length, qos, retain);
  if (accepted >= 0) nodeguard::note_publish();   // the dead-man switch of the guard counts the silence
  return accepted;
}

// publish() never waits for the client: the client holds its own lock while it runs the handlers of the incoming messages, and such a handler may be waiting for a lock of its module
// while the task that holds that lock publishes - each waiting for the other, for ever, with the watchdog of the idle tasks seeing nothing. A message goes into a short queue, in order,
// and a task of its own hands it to the client without holding anything. When the queue is full the oldest message is dropped (the newest state is the one that matters).
struct Outgoing { std::string topic; std::string payload; bool retained = false; };   // retained: QoS 1 and kept by the broker (only the planned-maintenance signal)
std::mutex g_out_lock;
std::deque<Outgoing> g_out;
SemaphoreHandle_t g_out_ready = nullptr;
constexpr std::size_t kOutMax = 48;

void outgoing_task(void*) {
  for (;;) {
    xSemaphoreTake(g_out_ready, pdMS_TO_TICKS(1000));
    for (;;) {
      Outgoing next;
      {
        std::lock_guard<std::mutex> guard(g_out_lock);
        if (g_out.empty()) break;
        next = std::move(g_out.front());
        g_out.pop_front();
      }
      if (g_connected && client_publish(next.topic.c_str(), next.payload.c_str(), static_cast<int>(next.payload.size()), next.retained ? 1 : 0, next.retained ? 1 : 0) >= 0) ++g_published;
      else ++g_dropped;
    }
  }
}


config::Broker current_broker(const config::Settings& s, int index) {
  // 1.. are the backup brokers that are switched on: one that is off is never tried.
  const config::Broker* backup = index > 0 ? config::enabled_at(s.mqtt.backup, static_cast<std::size_t>(index) - 1) : nullptr;
  if (backup == nullptr) return {s.mqtt.uri, s.mqtt.username, s.mqtt.password};
  return *backup;
}
int broker_count(const config::Settings& s) { return 1 + static_cast<int>(config::enabled_count(s.mqtt.backup)); }

// `direct` is the client of the event that is being handled: the handler runs with the client's own lock taken, so from there the message goes to THAT client and never through g_client_lock
// (another task holding g_client_lock while it waits for the client's lock would wait for this handler, which would be waiting for g_client_lock: a deadlock on every reconnection).
void publish_info(esp_mqtt_client_handle_t direct = nullptr);
void start_client(const config::Broker& broker);

void on_mqtt(void*, esp_event_base_t, int32_t event_id, void* data) {
  auto* event = static_cast<esp_mqtt_event_handle_t>(data);
  switch (event_id) {
    case MQTT_EVENT_CONNECTED: {
      g_connected = true;
      nodeguard::note_broker_connected(true);
      node_health::note_broker_connected();   // the health report counts how often the broker was reached
      ESP_LOGI(kTag, "MQTT connected to %s", current_broker(g_settings, g_broker_index).uri.c_str());
      {   // The other half of the last will: "online", kept by the broker until the will (or the next start) replaces it. The heartbeat repeats it, not retained.
        char birth[128];
        std::size_t birth_length = 0;
        if (g_health_topic[0] != 0 && armor::build_health(g_settings.node_id, wall_clock_ms(), true, birth, sizeof birth, birth_length) == armor::JsonResult::kOk)
          esp_mqtt_client_publish(event->client, g_health_topic, birth, static_cast<int>(birth_length), 1, 1);
      }
      const std::string filter = gpio::command_filter(g_settings.node_id);
      if (!filter.empty()) esp_mqtt_client_subscribe(event->client, filter.c_str(), 1);
      for (const Subscription& subscription : g_subscriptions) esp_mqtt_client_subscribe(event->client, subscription.topic.c_str(), 1);
      const std::string armed_topic = zonecontrol::armed_topic(g_settings.node_id);   // whether the perimeter is armed (only the rule that suspects a covered sensor looks at it)
      if (!armed_topic.empty()) esp_mqtt_client_subscribe(event->client, armed_topic.c_str(), 1);
      pins::publish_all();
      radar::publish_presence_now();
      perimeter_rt::on_broker_connected();   // the events that waited in flash go out, the zones say their state
      publish_info(event->client);
      break;
    }
    case MQTT_EVENT_DISCONNECTED:
      g_connected = false;
      nodeguard::note_broker_connected(false);
      ESP_LOGW(kTag, "MQTT disconnected; the broker will publish the last will");
      break;
    case MQTT_EVENT_ERROR: ESP_LOGW(kTag, "MQTT error (the broker refused the identity, or is not reachable)"); break;
    case MQTT_EVENT_DATA: {
      if (event->data_len != event->total_data_len || event->current_data_offset != 0) break;  // a command is a few bytes: never a fragment
      const std::string topic(event->topic, static_cast<std::size_t>(event->topic_len));
      if (event->retain && topic.ends_with("/command")) { ESP_LOGW(kTag, "a retained order on %s was ignored", topic.c_str()); break; }
      bool taken = false;
      for (const Subscription& subscription : g_subscriptions) {
        if (subscription.topic != topic) continue;
        subscription.on_message(topic, std::string(event->data, static_cast<std::size_t>(event->data_len)));
        taken = true;
      }
      if (taken) break;
      const std::string_view topic_text(topic), payload_text(event->data, static_cast<std::size_t>(event->data_len));
      if (topic_text == zonecontrol::armed_topic(g_settings.node_id)) {
        const int armed = zonecontrol::parse_armed(payload_text);
        if (armed >= 0) perimeter_rt::set_armed(armed == 1);
        break;
      }
      const std::string name = gpio::pin_of_command_topic(g_settings.node_id, topic_text);
      if (name.empty()) break;
      const pins::Outcome outcome = pins::command(name, payload_text, true);
      const zonecontrol::Order zone_word = zonecontrol::parse(payload_text);
      if (outcome == pins::Outcome::kUnknownPin && zone_word != zonecontrol::Order::kToggle && perimeter_rt::zone_order(name, zone_word)) break;   // a zone of the perimeter engine is a device too
      if (outcome != pins::Outcome::kOk) ESP_LOGW(kTag, "command for \"%s\" ignored (%s)", name.c_str(), outcome == pins::Outcome::kUnknownPin ? "no such pin" : (outcome == pins::Outcome::kPaused ? "the node is paused" : "not understood"));
      break;
    }
    default: break;
  }
}

void publish_health(bool online) {
  if (!g_connected) return;
  char topic[96];
  char payload[128];
  std::size_t length = 0;
  if (!armor::build_topic(g_settings.node_id, "health", topic, sizeof topic)) return;
  if (armor::build_health(g_settings.node_id, wall_clock_ms(), online, payload, sizeof payload, length) != armor::JsonResult::kOk) return;
  client_publish(topic, payload, static_cast<int>(length), 1);
}

// Tells the server where this node's own web panel is, so Studio can link to it. Sent when the node connects and every minute.
void publish_info(esp_mqtt_client_handle_t direct) {
  if (!g_connected) return;
  const network::Status net = network::status();
  if (!net.has_ip) return;
  char topic[96];
  char payload[512];   // a name of 48 characters in Chinese or Japanese is up to 288 bytes once escaped: 256 made the message fail and never be sent
  std::size_t length = 0;
  if (!armor::build_topic(g_settings.node_id, "info", topic, sizeof topic)) return;
  // A copy of the whole settings is a few kilobytes: kept on the heap, not on the stack of this small task (it left the telemetry task with 56 bytes of stack and a restart on saving the settings).
  const std::unique_ptr<config::Settings> current(new config::Settings(store::settings()));   // the name may have been changed in the panel since the start
  if (armor::build_info(g_settings.node_id, wall_clock_ms(), current->node_name, esp_app_get_description()->version, net.ip, 80, payload, sizeof payload, length, armor::kContractVersion) != armor::JsonResult::kOk) return;
  if (direct != nullptr) esp_mqtt_client_publish(direct, topic, payload, static_cast<int>(length), 1, 0);
  else client_publish(topic, payload, static_cast<int>(length), 1);
}

void publish_telemetry() {
  static bool warned_about_light = false;
  static bool warned_about_radars = false;
  if (!g_connected) return;
  if (!node_control::working()) return;   // paused or in standby by the server's order: no targets are published (the heartbeat still says the node is there)
  const float lux = armor::light_lux();
  if (!(lux >= 0.0f)) {  // unknown light: withhold, and say so once
    g_withheld = 1;
    if (!warned_about_light) { ESP_LOGW(kTag, "telemetry withheld: no ambient-light reading (see the light-sensor log, or set a light fallback in the settings for a bench test)"); warned_about_light = true; }
    return;
  }
  warned_about_light = false;
  // Radars that are not reporting must not look like an empty, quiet perimeter: say nothing and let the server call the node silent.
  if (!radar::any_fresh()) {
    g_withheld = 2;
    if (!warned_about_radars) { ESP_LOGW(kTag, "telemetry withheld: no radar is reporting (see the radar statistics)"); warned_about_radars = true; }
    return;
  }
  warned_about_radars = false;
  g_withheld = 0;
  armor::Track tracks[armor::kMaximumTracks];
  std::size_t count = radar::collect_tracks(tracks);
  // On the heap for the same reason as in publish_info(): the telemetry task has a small stack.
  const std::unique_ptr<config::Settings> current(new config::Settings(store::settings()));   // calibration and fusion may have changed in the panel since the start
  armor::calibration::apply_all(tracks, count, current->radars);
  count = armor::calibration::merge_overlap(tracks, count, current->fusion_merge_mm);
  if (!perimeter_rt::should_send_targets(tracks, count, static_cast<std::uint64_t>(esp_timer_get_time()) / 1000ULL)) return;   // the setting "stream": every frame, on change, or only now and then
  char topic[96];
  char payload[1600];
  std::size_t length = 0;
  if (!armor::build_topic(g_settings.node_id, "telemetry", topic, sizeof topic)) return;
  if (armor::build_telemetry(g_settings.node_id, wall_clock_ms(), lux, tracks, count, payload, sizeof payload, length) != armor::JsonResult::kOk) return;
  if (client_publish(topic, payload, static_cast<int>(length), 0) >= 0) ++g_published;
}

void heartbeat_task(void*) {
  std::uint64_t last_info_ms = 0;
  for (;;) {
    publish_health(true);
    const std::uint64_t now = static_cast<std::uint64_t>(esp_timer_get_time()) / 1000ULL;
    if (now - last_info_ms >= 60000) { last_info_ms = now; publish_info(); }
    vTaskDelay(pdMS_TO_TICKS(g_settings.mqtt.heartbeat_s * 1000));
  }
}

void telemetry_task(void*) {
  for (;;) {
    publish_telemetry();
    vTaskDelay(pdMS_TO_TICKS(g_settings.mqtt.telemetry_ms));
  }
}

static char g_will[128];
std::size_t g_will_length = 0;

// Builds and starts the MQTT client for one broker (the one above, or a backup); used both at start-up and whenever the
// watchdog switches to the next saved broker. The client this replaces, if any, must already be stopped and destroyed.
void start_client(const config::Broker& broker) {
  esp_mqtt_client_config_t config{};
  config.broker.address.uri = broker.uri.c_str();
  config.credentials.client_id = g_settings.node_id.c_str();
  config.credentials.username = broker.username.c_str();
  config.credentials.authentication.password = broker.password.c_str();
  config.session.keepalive = g_settings.mqtt.heartbeat_s * 2;
  config.session.last_will.topic = g_health_topic;
  config.session.last_will.msg = g_will;
  config.session.last_will.msg_len = static_cast<int>(g_will_length);
  config.session.last_will.qos = 1;
  config.session.last_will.retain = 1;   // the last state stays on the broker: a server that starts later learns that the node is gone
  // Encrypted link (off unless the owner turned it on in the panel): only the authority stored in the settings is trusted, the certificate of the broker must be signed by it and must vouch for
  // the name or the address in the URL (the client checks the host name: skip_cert_common_name_check stays off). g_settings is never changed after start(), so the text outlives the client.
  if (g_settings.mqtt.tls && !g_settings.mqtt.ca_pem.empty() && mqtt_tls::uri_is_tls(broker.uri)) {
    config.broker.verification.certificate = g_settings.mqtt.ca_pem.c_str();
    config.broker.verification.certificate_len = g_settings.mqtt.ca_pem.size() + 1;
    config.broker.verification.use_global_ca_store = false;
    config.broker.verification.skip_cert_common_name_check = false;
    config.task.stack_size = 8192;   // the handshake runs in the client's task and needs more than the default
  } else {
#ifdef ARMOR_MQTT_HAS_CA  // certs/ca.pem exists: main/CMakeLists.txt embeds it
    extern const char ca_pem_start[] asm("_binary_ca_pem_start");
    config.broker.verification.certificate = ca_pem_start;
#endif
  }
  esp_mqtt_client_handle_t client = esp_mqtt_client_init(&config);
  // A client that cannot be made (an address that is not valid, no memory for a moment) is not a reason to restart the node over and over: it is said, the node goes on without a broker
  // (its radars and its panel keep working), and the watchdog tries again.
  if (client == nullptr) { ESP_LOGE(kTag, "the MQTT client could not be created for %s", broker.uri.c_str()); return; }
  if (esp_mqtt_client_register_event(client, MQTT_EVENT_ANY, on_mqtt, nullptr) != ESP_OK) { ESP_LOGE(kTag, "the MQTT client could not be set up"); esp_mqtt_client_destroy(client); return; }
  { std::lock_guard<std::mutex> guard(g_client_lock); g_client = client; }   // before it starts: its first events may publish
  if (esp_mqtt_client_start(client) != ESP_OK) {
    ESP_LOGE(kTag, "the MQTT client could not be started");
    { std::lock_guard<std::mutex> guard(g_client_lock); if (g_client == client) g_client = nullptr; }
    esp_mqtt_client_destroy(client);
  }
}

constexpr int kBrokerCheckEverySeconds = 10;
constexpr int kBrokerBadRoundsBeforeSwitch = 3;   // about 30 s disconnected before trying the next saved broker

// Whether something answers at the address of a broker: a TCP connection, tried for at most three seconds. (The watchdog asks before it leaves a broker that works for one that did not.)
bool broker_answers(const std::string& uri) {
  const broker_uri::HostPort where = broker_uri::parse(uri);
  if (!where.ok) return false;
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* found = nullptr;
  if (getaddrinfo(where.host.c_str(), std::to_string(where.port).c_str(), &hints, &found) != 0 || found == nullptr) return false;
  bool answered = false;
  const int sock = socket(found->ai_family, found->ai_socktype, found->ai_protocol);
  if (sock >= 0) {
    fcntl(sock, F_SETFL, fcntl(sock, F_GETFL, 0) | O_NONBLOCK);
    const int result = connect(sock, found->ai_addr, found->ai_addrlen);
    if (result == 0) answered = true;
    else if (errno == EINPROGRESS) {
      fd_set writable;
      FD_ZERO(&writable);
      FD_SET(sock, &writable);
      timeval wait{3, 0};
      int error = 0;
      socklen_t size = sizeof error;
      if (select(sock + 1, nullptr, &writable, nullptr, &wait) > 0 && getsockopt(sock, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == 0) answered = true;
    }
    close(sock);
  }
  freeaddrinfo(found);
  return answered;
}

// The same idea as main/network.cpp's Wi-Fi link watchdog, for the broker: tried only when the connection has stayed down
// for a while, and only when another saved broker exists - never while the one above still works.
void broker_watchdog_task(void*) {
  int bad_rounds = 0;
  linkwatch::BackupReturn back_to_first;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(kBrokerCheckEverySeconds * 1000));
    if (g_connected) {
      bad_rounds = 0;
      // On a saved broker that is not the first one for half an hour: the first one is tried again (it used to be forgotten until the next restart). If it is still down the watchdog
      // moves on to the next saved one after the usual wait.
      // The rule (when to ask, and to go back only when the first broker answers) is core/link_watch.hpp's, tested on a computer: leaving a broker that works for one that is still down
      // cost a minute of silence every half hour.
      const config::Broker first = current_broker(g_settings, 0);
      const linkwatch::BackStep step = back_to_first.connected_round(g_broker_index, kBrokerCheckEverySeconds, [&first]() { return broker_answers(first.uri); });
      if (step == linkwatch::BackStep::kFirstStillDown) { ESP_LOGI(kTag, "the first saved broker (%s) does not answer yet: staying on the one that works", first.uri.c_str()); continue; }
      if (step == linkwatch::BackStep::kGoBack) {
        g_broker_index = 0;
        ESP_LOGI(kTag, "back to the first saved broker (%s): it answers again", first.uri.c_str());
        esp_mqtt_client_handle_t old = nullptr;
        { std::lock_guard<std::mutex> guard(g_client_lock); old = g_client; g_client = nullptr; }
        g_connected = false;
        if (old != nullptr) { esp_mqtt_client_stop(old); esp_mqtt_client_destroy(old); }
        start_client(first);
      }
      continue;
    }
    back_to_first.reset();
    bool no_client = false;
    { std::lock_guard<std::mutex> guard(g_client_lock); no_client = g_client == nullptr; }
    if (no_client) {   // the client could not be created or started: it is tried again, after about half a minute
      if (++bad_rounds >= kBrokerBadRoundsBeforeSwitch) { bad_rounds = 0; start_client(current_broker(g_settings, g_broker_index)); }
      continue;
    }
    const int total = broker_count(g_settings);
    if (total <= 1) continue;
    bad_rounds += 1;
    if (bad_rounds < kBrokerBadRoundsBeforeSwitch) continue;
    bad_rounds = 0;
    g_broker_index = (g_broker_index + 1) % total;
    const config::Broker broker = current_broker(g_settings, g_broker_index);
    ESP_LOGW(kTag, "the broker has not answered in a while: trying the next saved one (%s)", broker.uri.c_str());
    esp_mqtt_client_handle_t old = nullptr;
    { std::lock_guard<std::mutex> guard(g_client_lock); old = g_client; g_client = nullptr; }
    if (old != nullptr) { esp_mqtt_client_stop(old); esp_mqtt_client_destroy(old); }
    start_client(broker);
  }
}

// Waits for an address, then starts the clock and the broker connection once. The radars and the pins keep running meanwhile.
void link_task(void*) {
  while (!network::has_ip()) vTaskDelay(pdMS_TO_TICKS(500));
  // The clock itself is clock_sync.cpp's (it starts without a broker too); the link only waits for it to hold a real date.
  if (!armor::build_topic(g_settings.node_id, "health", g_health_topic, sizeof g_health_topic)) vTaskDelete(nullptr);
  // The last will carries the node's time at connection (the time since it started when its clock is not set yet); the server always applies an offline message, whatever its timestamp.
  if (armor::build_health(g_settings.node_id, wall_clock_ms(), false, g_will, sizeof g_will, g_will_length) != armor::JsonResult::kOk) vTaskDelete(nullptr);

  // The certificate of the broker has dates: with the encryption on, the node waits (two minutes at most) for its clock before it connects, or a clock still at 1970 would refuse every certificate.
  if (g_settings.mqtt.tls) for (int waited = 0; waited < 120 && !clock_is_set(); ++waited) vTaskDelay(pdMS_TO_TICKS(1000));
  start_client(current_broker(g_settings, g_broker_index));
  nodeguard::expect_task("mqtt-link-wd");
  memory::start_task(broker_watchdog_task, "mqtt-link-wd", 4096, nullptr, 2);   // counts seconds and restarts the client: no flash, so its stack is in the external RAM
  vTaskDelete(nullptr);
}
}  // namespace

void start(const config::Settings& settings) {
  g_settings = settings;
  g_broker_index = 0;
  if (!settings.mqtt.enabled || settings.mqtt.uri.empty()) {
    ESP_LOGW(kTag, "no broker is set up: the node serves its panel and runs its radars and pins, and sends nothing");
    return;
  }
  g_enabled = true;
  nodeguard::note_broker_in_use();
  g_out_ready = xSemaphoreCreateBinary();
  // The tasks that must exist for the node to be worth anything are made here, before the network is up and before Bluetooth starts: once the radio has taken its memory the node ran for days
  // without its telemetry task. They publish only while the broker is connected, so they can wait. heartbeat and telemetry only build a message and hand it to the client (no flash).
  nodeguard::expect_task("mqtt-out");
  nodeguard::expect_task("heartbeat");
  nodeguard::expect_task("telemetry");
  memory::start_task(heartbeat_task, "heartbeat", 4096, nullptr, 4);
  memory::start_task(telemetry_task, "telemetry", 6144, nullptr, 4);
  memory::start_task(outgoing_task, "mqtt-out", 4096, nullptr, 4);   // hands queued messages to the client: no flash, so its stack is in the external RAM
  xTaskCreate(link_task, "mqtt-link", 6144, nullptr, 4, nullptr);
}

void subscribe(const std::string& topic, MessageHandler on_message) {
  if (!topic.empty() && on_message) g_subscriptions.push_back({topic, std::move(on_message)});
}

bool connected() { return g_connected; }
bool clock_is_set() { return std::time(nullptr) > 1700000000; }

// The server ignores a message older than the last one it accepted from a node, so timestamps are wall-clock time that survives a reboot. A node whose clock is not set yet
// (no time server reached, no internet) must not fall silent because of it, least of all a security node: it tells the time since it started, which is not a date, and the
// server stamps such a message with the moment it receives it.
std::uint64_t wall_clock_ms() {
  if (!clock_is_set()) return static_cast<std::uint64_t>(esp_timer_get_time()) / 1000ULL;
  timeval tv{};
  gettimeofday(&tv, nullptr);
  return static_cast<std::uint64_t>(tv.tv_sec) * 1000ULL + static_cast<std::uint64_t>(tv.tv_usec) / 1000ULL;
}

void publish(const std::string& topic, const std::string& payload) {
  if (!g_connected || g_out_ready == nullptr) return;
  {
    std::lock_guard<std::mutex> guard(g_out_lock);
    if (g_out.size() >= kOutMax) { g_out.pop_front(); ++g_dropped; }
    g_out.push_back({topic, payload, false});
  }
  xSemaphoreGive(g_out_ready);
}

// The same, retained and at QoS 1: for the one message the broker has to keep, the node's planned-maintenance signal (active, or cleared when the node is back).
void publish_retained(const std::string& topic, const std::string& payload) {
  if (!g_connected || g_out_ready == nullptr) return;
  {
    std::lock_guard<std::mutex> guard(g_out_lock);
    if (g_out.size() >= kOutMax) { g_out.pop_front(); ++g_dropped; }
    g_out.push_back({topic, payload, true});
  }
  xSemaphoreGive(g_out_ready);
}

bool publish_event(const std::string& topic, const std::string& payload) {
  if (!g_connected) return false;
  return client_publish(topic.c_str(), payload.c_str(), static_cast<int>(payload.size()), 1) >= 0;
}

Status status() {
  Status s;
  s.enabled = g_enabled;
  s.connected = g_connected;
  s.clock_set = clock_is_set();
  s.published = g_published;
  s.withheld = g_withheld == 1 ? "light" : g_withheld == 2 ? "radars" : "";
  return s;
}

}  // namespace armor::mqtt_link
