// ARMOR-NODE-RADAR - the sensors on the three serial ports: the UARTs, the report frames, their health, and the command channel of each model.
// Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>. GPL-3.0-or-later.
#include "radar_manager.hpp"
#include "node_control.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
extern "C" {
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sdkconfig.h"
}
#include "core/frame_framer.hpp"
#include "core/gpio_logic.hpp"
#include "core/json.hpp"
#include "core/ld2450.hpp"
#include "core/ld2461.hpp"
#include "core/pet_filter.hpp"
#include "core/presence.hpp"
#include "core/sensor_bluetooth.hpp"
#include "core/sensor_identity.hpp"
#include "core/sensor_model.hpp"
#include "core/track_stabiliser.hpp"
#include "core/uart_wake.hpp"
#include "node_guard.hpp"
#include "core/var_framer.hpp"

namespace armor::radar {
namespace {
constexpr char kTag[] = "armor-radar";
constexpr std::array<uart_port_t, 3> kUarts{UART_NUM_0, UART_NUM_1, UART_NUM_2};
constexpr int kAnswerTimeoutMs = 600;
constexpr std::uint64_t kPresenceRepeatMs = 30000;
constexpr int kUartEventQueue = 8;   // events kept per line while the reader task is busy; the queue set below is as long as the three together

struct Line {
  bool enabled = false;
  int rx = -1, tx = -1;
  sensors::Model model = sensors::Model::kLd2450;
  std::string name;
  // one of these framers is used, according to the model
  armor::FrameFramer framer{armor::ld2450::protocol()};   // LD2450
  armor::TrackStabiliser stabiliser;                       // the tracks of a tracker keep their identity from frame to frame
  std::unique_ptr<armor::VarFramer> var;                   // every other model
  ld2450cmd::AckParser acks;                               // the command family (LD2450, LD2410, LD2412) answers in FD FC FB FA frames
  QueueHandle_t answers = nullptr;                         // Ack structures from the reader task to whoever is running a command
  QueueHandle_t frame_answers = nullptr;                   // LD2461: the frames that are not reports
  std::mutex command_lock;                                 // one command at a time on a sensor
  std::string firmware;
  sensorid::Identity identity;                             // who the sensor says it is (firmware, address, Bluetooth), guarded by g_data_lock
  btguard::Guard guard;                                    // what to do about the sensor's own Bluetooth radio
  std::atomic<bool> bridge{false};                         // the serial bridge has the port: nothing here reads or writes it
  std::uint32_t baud = 0;                                  // the speed the sensor is read at
  std::uint32_t pet_ignored = 0;
  std::string gates;                                       // LD2412 with gates set: the state of that rule, for the panel
  int tracking_mode = 0;
  // frames per second over a sliding window
  std::uint32_t frames_at_window_start = 0;
  double fps = 0.0;
  // what the latest frames said
  std::uint32_t coordinate_frames = 0;                     // LD2461: reports of coordinates (a module left on zones-only sends none)
  bool zones_known = false;
  bool zone_occupied[3] = {false, false, false};           // LD2461
  presence::Reading reading;                               // LD2410 family
  presence::Mr24State mr24;
  int published_present = -1;
  int published_distance = -1;
  std::uint64_t published_at_ms = 0;
};

std::array<Line, 3> g_lines;
std::mutex g_data_lock;          // the track set, the counters, the readings and the fps windows
// What a command learns about a sensor (its firmware text, its report mode) is written under the same lock that status() reads it with: a std::string written while another task reads it is not safe.
void set_line_firmware(Line& line, const std::string& text) { std::lock_guard<std::mutex> guard(g_data_lock); line.firmware = text; }
void set_line_mode(Line& line, int mode) { std::lock_guard<std::mutex> guard(g_data_lock); line.tracking_mode = mode; }
void set_line_identity(Line& line, const sensorid::Firmware& firmware, std::uint64_t now) {
  std::lock_guard<std::mutex> guard(g_data_lock);
  line.identity.firmware = firmware;
  line.identity.read_at_ms = now == 0 ? 1 : now;
  line.firmware = firmware.known ? firmware.text : "";
}
void set_line_mac(Line& line, const sensorid::Mac& mac) {
  std::lock_guard<std::mutex> guard(g_data_lock);
  line.identity.mac = mac;
  if (mac.bluetooth != sensorid::Bluetooth::kUnknown) line.identity.bluetooth = mac.bluetooth;
}
void set_line_serial(Line& line, const std::string& serial) { std::lock_guard<std::mutex> guard(g_data_lock); line.identity.serial = serial; }
armor::TrackSet g_tracks;
armor::RadarHealth g_health;
pet::Rule g_pet_rule;               // guarded by g_data_lock
bool g_close_bluetooth = true;      // guarded by g_data_lock
framecap::Capture g_capture;       // the last frames, off until the settings turn it on; guarded by g_data_lock
EventSink g_event_sink;             // guarded by g_data_lock
Publisher g_publish;
std::string g_node_id;
bool g_republish = false;        // set when the broker (re)connects: every presence sensor says its state again

std::uint64_t monotonic_ms() { return static_cast<std::uint64_t>(esp_timer_get_time()) / 1000ULL; }

// The reader task sleeps on the event queues of the serial lines (system.reader_idle_ms; 0 keeps the polling of the first versions). A line whose queue could not be made or joined
// to the set is simply polled: g_wake_set stays null and the task falls back to looking every uartwake::kPollMs.
QueueSetHandle_t g_wake_set = nullptr;
std::array<QueueHandle_t, 3> g_uart_events{};
int g_reader_idle_ms = uartwake::kIdleMsDefault;
uartwake::Pacer g_pacer;   // touched by the reader task only

void configure_uart(std::size_t index, int rx_pin, int tx_pin, int baud) {
  const uart_port_t uart = kUarts[index];
  uart_config_t config{};
  config.baud_rate = baud;
  config.data_bits = UART_DATA_8_BITS;
  config.parity = UART_PARITY_DISABLE;
  config.stop_bits = UART_STOP_BITS_1;
  config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
  config.source_clk = UART_SCLK_DEFAULT;
  ESP_ERROR_CHECK(uart_param_config(uart, &config));
  ESP_ERROR_CHECK(uart_set_pin(uart, tx_pin >= 0 ? tx_pin : UART_PIN_NO_CHANGE, rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
  if (g_wake_set != nullptr) {
    // The driver posts an event for every burst of bytes (and for an overflow or a line error); the reader task takes them from the set.
    ESP_ERROR_CHECK(uart_driver_install(uart, 2048, 0, kUartEventQueue, &g_uart_events[index], 0));
    if (g_uart_events[index] == nullptr || xQueueAddToSet(g_uart_events[index], g_wake_set) != pdPASS) {
      ESP_LOGW(kTag, "UART%u: the event queue could not join the set; the task looks at it every %u ms", static_cast<unsigned>(index), uartwake::kPollMs);
      g_uart_events[index] = nullptr;
      g_wake_set = nullptr;   // one line without events: the whole task goes back to looking (the lines already joined only fill their small queues, which is harmless)
    }
  } else {
    ESP_ERROR_CHECK(uart_driver_install(uart, 2048, 0, 0, nullptr, 0));
  }
}

uartwake::Event wake_event(uart_event_type_t type) {
  switch (type) {
    case UART_DATA: return uartwake::Event::kData;
    case UART_FIFO_OVF: return uartwake::Event::kFifoOverflow;
    case UART_BUFFER_FULL: return uartwake::Event::kBufferFull;
    case UART_BREAK: return uartwake::Event::kBreak;
    case UART_PARITY_ERR: return uartwake::Event::kParityError;
    case UART_FRAME_ERR: return uartwake::Event::kFrameError;
    default: return uartwake::Event::kOther;
  }
}

#if CONFIG_ARMOR_RADAR_HEX_DUMP
void dump_frame(std::uint8_t radar, const std::uint8_t* bytes, std::size_t length) {
  static int dumped[3] = {0, 0, 0};
  if (dumped[radar - 1] >= CONFIG_ARMOR_RADAR_HEX_DUMP_FRAMES) return;
  ++dumped[radar - 1];
  char text[3 * armor::ld2450::kFrameLength + 1];
  std::size_t at = 0;
  for (std::size_t i = 0; i < length && at + 3 < sizeof text; ++i) at += static_cast<std::size_t>(std::snprintf(text + at, sizeof text - at, "%02x", bytes[i]));
  ESP_LOGI(kTag, "FRAME r%u %s", static_cast<unsigned>(radar), text);
}
#endif

void log_statistics(std::uint64_t now) {
  if (g_wake_set != nullptr) {
    const uartwake::Counters& wake = g_pacer.counters();
    ESP_LOGI(kTag, "reader: %u turns, %u idle; wake-ups %u/%u/%u, overflows %u/%u/%u, line errors %u/%u/%u", static_cast<unsigned>(wake.polls), static_cast<unsigned>(wake.idle_wakeups),
             static_cast<unsigned>(wake.line[0].wakeups), static_cast<unsigned>(wake.line[1].wakeups), static_cast<unsigned>(wake.line[2].wakeups),
             static_cast<unsigned>(wake.line[0].overruns), static_cast<unsigned>(wake.line[1].overruns), static_cast<unsigned>(wake.line[2].overruns),
             static_cast<unsigned>(wake.line[0].line_errors), static_cast<unsigned>(wake.line[1].line_errors), static_cast<unsigned>(wake.line[2].line_errors));
  }
  for (std::size_t i = 0; i < 3; ++i) {
    if (!g_lines[i].enabled) continue;
    const std::uint8_t radar = static_cast<std::uint8_t>(i + 1);
    const armor::RadarCounters counters = g_health.counters(radar);
    const armor::RadarState state = g_health.state(radar, now);
    const char* model = sensors::to_text(g_lines[i].model);
    if (state == armor::RadarState::kReporting && !g_health.frozen(radar, now)) ESP_LOGI(kTag, "sensor %u (%s): %s, %.1f frames/s, %u frames, %u bad, %u bytes", radar, model, armor::RadarHealth::describe(state), g_lines[i].fps,
                                                        static_cast<unsigned>(counters.frames), static_cast<unsigned>(counters.bad_frames), static_cast<unsigned>(counters.bytes));
    else ESP_LOGW(kTag, "sensor %u (%s): %s (%u bytes, %u frames, %u bad)", radar, model, g_health.describe_line(radar, now), static_cast<unsigned>(counters.bytes), static_cast<unsigned>(counters.frames), static_cast<unsigned>(counters.bad_frames));
  }
}

std::string hex_of(const std::uint8_t* bytes, std::size_t length) {
  std::string out;
  char two[4];
  for (std::size_t i = 0; i < length; ++i) { std::snprintf(two, sizeof two, "%02x", bytes[i]); out += two; }
  return out;
}

// ---- what each model's bytes become ------------------------------------------------------------------------------------------------

void feed_ld2450(Line& line, std::uint8_t sensor_id, const std::uint8_t* buffer, std::size_t read) {
  ld2450cmd::Ack ack;
  for (std::size_t b = 0; b < read; ++b) if (line.acks.feed(buffer[b], ack)) xQueueSend(line.answers, &ack, 0);
  line.framer.feed(buffer, read, [&](const std::uint8_t* bytes, std::size_t length) {
    armor::ld2450::Frame frame;
    std::lock_guard<std::mutex> guard(g_data_lock);
    if (!armor::ld2450::decode_frame(bytes, length, frame)) { g_health.frame_bad(sensor_id); return; }
    g_health.frame_ok(sensor_id, monotonic_ms());
    g_capture.push(sensor_id, bytes, length);
#if CONFIG_ARMOR_RADAR_HEX_DUMP
    dump_frame(sensor_id, bytes, length);
#endif
    armor::Track tracks[armor::ld2450::kTargetsPerFrame];
    std::size_t count = armor::ld2450::to_tracks(sensor_id, frame, tracks);
    g_health.frame_content(sensor_id, bytes, length, count > 0, monotonic_ms());
#if CONFIG_ARMOR_TRACK_STABILISER
    armor::Track stable[armor::kTracksPerRadar];
    count = line.stabiliser.update(tracks, count, monotonic_ms(), stable);
    g_tracks.update(sensor_id, stable, count, monotonic_ms());
#else
    g_tracks.update(sensor_id, tracks, count, monotonic_ms());
#endif
  });
}

void feed_ld2461(Line& line, std::uint8_t sensor_id, const std::uint8_t* buffer, std::size_t read) {
  line.var->feed(buffer, read, [&](const std::uint8_t* bytes, std::size_t length) {
    ld2461::Frame frame;
    const bool valid = ld2461::parse(bytes, length, frame);
    if (valid && frame.command != ld2461::kReportCoordinates && frame.command != ld2461::kReportZones) { xQueueSend(line.frame_answers, &frame, 0); return; }   // an answer to a command
    std::lock_guard<std::mutex> guard(g_data_lock);
    if (!valid) { g_health.frame_bad(sensor_id); return; }
    g_health.frame_ok(sensor_id, monotonic_ms());
    if (frame.command == ld2461::kReportCoordinates) {
      armor::Track tracks[ld2461::kMaxTargets];
      std::size_t count = ld2461::to_tracks(sensor_id, frame, tracks);
      g_health.frame_content(sensor_id, bytes, length, count > 0, monotonic_ms());
#if CONFIG_ARMOR_TRACK_STABILISER
      armor::Track stable[armor::kTracksPerRadar];
      count = line.stabiliser.update(tracks, count, monotonic_ms(), stable);
      g_tracks.update(sensor_id, stable, count, monotonic_ms());
#else
      g_tracks.update(sensor_id, tracks, count, monotonic_ms());
#endif
      ++line.coordinate_frames;
    } else {
      line.zones_known = ld2461::zone_occupancy(frame, line.zone_occupied);
    }
  });
}

void feed_report_family(Line& line, std::uint8_t sensor_id, presence::Family family, const std::uint8_t* buffer, std::size_t read) {
  ld2450cmd::Ack ack;
  for (std::size_t b = 0; b < read; ++b) if (line.acks.feed(buffer[b], ack)) xQueueSend(line.answers, &ack, 0);
  line.var->feed(buffer, read, [&](const std::uint8_t* bytes, std::size_t length) {
    presence::Reading reading;
    std::lock_guard<std::mutex> guard(g_data_lock);
    if (!presence::decode_report(family, bytes, length, reading)) { g_health.frame_bad(sensor_id); return; }
    g_health.frame_ok(sensor_id, monotonic_ms());
    bool was_pet = false;
    line.reading = pet::filtered(reading, g_pet_rule, was_pet);   // a small, weak target near the sensor is nobody when the rule is on
    if (was_pet) ++line.pet_ignored;
  });
}

void feed_mr24(Line& line, std::uint8_t sensor_id, const std::uint8_t* buffer, std::size_t read) {
  line.var->feed(buffer, read, [&](const std::uint8_t* bytes, std::size_t length) {
    presence::Mr24Event event;
    std::lock_guard<std::mutex> guard(g_data_lock);
    if (!presence::decode_mr24(bytes, length, event)) { g_health.frame_bad(sensor_id); return; }
    g_health.frame_ok(sensor_id, monotonic_ms());
    line.mr24.apply(event);
  });
}

// ---- presence sensors as devices of the server -------------------------------------------------------------------------------------

// Whether the sensor of line `index` has been heard recently enough for its last word to still count. Call with the data lock held.
bool heard(const Line& line, std::size_t index, std::uint64_t now) {
  const armor::RadarCounters& counters = g_health.counters(static_cast<std::uint8_t>(index + 1));
  return presence::still_heard(line.model == sensors::Model::kMr24hpc1, line.tx >= 0, counters.frames, counters.last_frame_ms, now);
}

// What a presence sensor knows now: 1 somebody, 0 nobody, -1 not yet, and the distance in centimetres or -1. Call with the data lock held.
void presence_now(const Line& line, int& present, int& distance) {
  present = -1;
  distance = -1;
  switch (line.model) {
    case sensors::Model::kLd2410: case sensors::Model::kLd2412: case sensors::Model::kLd2410s:
      if (line.reading.valid) { present = line.reading.present ? 1 : 0; distance = line.reading.present ? line.reading.distance_cm : -1; }
      break;
    case sensors::Model::kMr24hpc1:
      if (line.mr24.known) present = line.mr24.occupied ? 1 : 0;
      break;
    default: break;
  }
}

void publish_presence_devices(std::uint64_t now) {
  if (!node_control::working()) return;   // paused or in standby by the server's order: no presence is published
  struct Message { std::string topic, payload; };
  Message messages[3];
  std::size_t count = 0;
  {
    std::lock_guard<std::mutex> guard(g_data_lock);
    for (std::size_t index = 0; index < 3; ++index) {
      Line& line = g_lines[index];
      if (!line.enabled || sensors::info(line.model).tracker) continue;
      if (!heard(line, index, now)) {   // a lost sensor says nothing: its last word is forgotten, and the first one after it comes back is published at once
        line.reading = presence::Reading{};
        line.mr24.known = false;
        line.published_present = -1;
        continue;
      }
      int present = -1, distance = -1;
      presence_now(line, present, distance);
      if (present < 0) continue;
      const bool changed = present != line.published_present;
      if (!changed && !g_republish && now - line.published_at_ms < kPresenceRepeatMs) continue;
      messages[count].topic = gpio::topic(g_node_id, line.name, "state");
      messages[count].payload = presence::device_payload(present == 1, distance);
      ++count;
      line.published_present = present;
      line.published_distance = distance;
      line.published_at_ms = now;
    }
    g_republish = false;
  }
  if (!g_publish) return;
  for (std::size_t i = 0; i < count; ++i) if (!messages[i].topic.empty()) g_publish(messages[i].topic, messages[i].payload);
}

// The MR24 speaks only on change: asking for its heartbeat tells a quiet room from a lost sensor. A line busy with a command is left alone.
void ask_mr24_heartbeats() {
  std::uint8_t frame[16];
  const std::size_t length = presence::mr24_build_heartbeat_query(frame, sizeof frame);
  for (std::size_t i = 0; i < 3; ++i) {
    Line& line = g_lines[i];
    if (!line.enabled || line.bridge || line.model != sensors::Model::kMr24hpc1 || line.tx < 0) continue;
    std::unique_lock<std::mutex> command(line.command_lock, std::try_to_lock);
    if (command.owns_lock()) uart_write_bytes(kUarts[i], reinterpret_cast<const char*>(frame), length);
  }
}

// Drains the UARTs through the framers of each model.
void reader_task(void*) {
  std::uint8_t buffer[128];
  std::uint64_t last_stats = 0, last_window = 0, last_poll = 0;
  const int beat_id = nodeguard::watch_task("radar");   // the guard looks for a task that stays silent (core/task_beat.hpp)
  for (;;) {
    nodeguard::beat(beat_id);
    // Sleep until a sensor says something, or until the periodic work is due (see core/uart_wake.hpp). Every entry of the set is answered by taking the event from the queue it names:
    // that is how a queue set is kept in step with its members.
    unsigned woken = 0;
    bool flush[3] = {false, false, false};
    if (g_wake_set != nullptr) {
      QueueSetMemberHandle_t member = xQueueSelectFromSet(g_wake_set, pdMS_TO_TICKS(uartwake::sleep_ms(monotonic_ms(), last_window, last_stats, g_reader_idle_ms)));
      while (member != nullptr) {
        for (std::size_t i = 0; i < 3; ++i) {
          if (member != g_uart_events[i]) continue;
          uart_event_t event;
          if (xQueueReceive(g_uart_events[i], &event, 0) == pdTRUE) {
            woken |= 1u << i;
            if (g_pacer.note(i, wake_event(event.type)).flush) flush[i] = true;
          }
          break;
        }
        member = xQueueSelectFromSet(g_wake_set, 0);
      }
      g_pacer.turn(woken);
    }
    for (std::size_t i = 0; i < 3; ++i) {
      Line& line = g_lines[i];
      if (flush[i] && line.enabled && !line.bridge) uart_flush_input(kUarts[i]);   // an overflow: what is queued is cut frames, the framers start again at the next header
      if (!line.enabled || line.bridge) continue;
      // everything that has arrived, not one slice of it: with the wake-ups spaced the ring buffer holds tens of milliseconds of the fastest sensor
      for (int round = 0; round < 16; ++round) {
        const int read = uart_read_bytes(kUarts[i], buffer, sizeof buffer, 0);
        if (read <= 0) break;
        const std::uint8_t sensor_id = static_cast<std::uint8_t>(i + 1);
        {
          std::lock_guard<std::mutex> guard(g_data_lock);
          g_health.bytes_received(sensor_id, buffer, static_cast<std::size_t>(read));
        }
        const std::size_t bytes = static_cast<std::size_t>(read);
        switch (line.model) {
          case sensors::Model::kLd2450: feed_ld2450(line, sensor_id, buffer, bytes); break;
          case sensors::Model::kLd2461: feed_ld2461(line, sensor_id, buffer, bytes); break;
          case sensors::Model::kLd2410: feed_report_family(line, sensor_id, presence::Family::kLd2410, buffer, bytes); break;
          case sensors::Model::kLd2412: feed_report_family(line, sensor_id, presence::Family::kLd2412, buffer, bytes); break;
          case sensors::Model::kLd2410s: feed_report_family(line, sensor_id, presence::Family::kLd2410s, buffer, bytes); break;
          case sensors::Model::kMr24hpc1: feed_mr24(line, sensor_id, buffer, bytes); break;
        }
        if (static_cast<std::size_t>(read) < sizeof buffer) break;
      }
    }
    const std::uint64_t now = monotonic_ms();
    if (now - last_window >= uartwake::kWindowEveryMs) {
      std::lock_guard<std::mutex> guard(g_data_lock);
      for (std::size_t i = 0; i < 3; ++i) {
        Line& line = g_lines[i];
        const std::uint32_t frames = g_health.counters(static_cast<std::uint8_t>(i + 1)).frames;
        line.fps = last_window == 0 ? 0.0 : (frames - line.frames_at_window_start) * 1000.0 / static_cast<double>(now - last_window);
        line.frames_at_window_start = frames;
      }
      last_window = now;
    }
    if (now - last_stats >= uartwake::kStatsEveryMs) { last_stats = now; log_statistics(now); }
    if (now - last_poll >= presence::kMr24PollMs) { last_poll = now; ask_mr24_heartbeats(); }
    publish_presence_devices(now);
    if (g_wake_set == nullptr) vTaskDelay(pdMS_TO_TICKS(uartwake::kPollMs));
  }
}

// ---- commands ------------------------------------------------------------------------------------------------------------------

// Sends one frame and waits for the acknowledgement of `expected` (0: any). True when the module answered and the status said done.
bool exchange(Line& line, std::size_t index, const std::uint8_t* frame, std::size_t length, std::uint16_t expected, ld2450cmd::Ack& ack, CommandResult& result, bool status_is_data = false) {
  xQueueReset(line.answers);
  uart_write_bytes(kUarts[index], reinterpret_cast<const char*>(frame), length);
  const std::uint64_t deadline = monotonic_ms() + kAnswerTimeoutMs;
  for (;;) {
    const std::uint64_t now = monotonic_ms();
    if (now >= deadline) { result.error = "no_answer"; return false; }
    if (xQueueReceive(line.answers, &ack, pdMS_TO_TICKS(deadline - now)) != pdTRUE) { result.error = "no_answer"; return false; }
    result.last_answer_hex = hex_of(ack.data, ack.data_length);
    if (expected != 0 && ack.command != expected) continue;  // an answer to something older
    if (!ack.ok && !status_is_data) { result.error = "refused"; return false; }
    return true;
  }
}

// The LD2461's exchange: its answers are ordinary frames, and the command they answer is the one they carry.
bool exchange_ld2461(Line& line, std::size_t index, const std::uint8_t* frame, std::size_t length, std::uint8_t expected, ld2461::Frame& answer, CommandResult& result) {
  xQueueReset(line.frame_answers);
  uart_write_bytes(kUarts[index], reinterpret_cast<const char*>(frame), length);
  const std::uint64_t deadline = monotonic_ms() + kAnswerTimeoutMs;
  for (;;) {
    const std::uint64_t now = monotonic_ms();
    if (now >= deadline) { result.error = "no_answer"; return false; }
    if (xQueueReceive(line.frame_answers, &answer, pdMS_TO_TICKS(deadline - now)) != pdTRUE) { result.error = "no_answer"; return false; }
    std::uint8_t raw[1 + ld2461::kMaxValue];
    raw[0] = answer.command;
    for (std::size_t i = 0; i < answer.value_length; ++i) raw[1 + i] = answer.value[i];
    result.last_answer_hex = hex_of(raw, 1 + answer.value_length);
    if (answer.command != expected) continue;
    return true;
  }
}

// The command family (LD2450, and the LD2410 and LD2412 which share its framing): enter configuration, the command, leave configuration.
CommandResult run_command_family(std::size_t index, Op op, bool flag, const ld2450cmd::ZoneFilter* zones) {
  CommandResult result;
  Line& line = g_lines[index];
  std::uint8_t frame[ld2450cmd::kMaxFrame];
  ld2450cmd::Ack ack;
  // 1. enter configuration mode (twice if the first try is not answered: the module may be in the middle of a report)
  std::size_t length = ld2450cmd::build_enable_configuration(frame, sizeof frame);
  bool entered = exchange(line, index, frame, length, ld2450cmd::kEnableConfiguration, ack, result);
  if (!entered) { vTaskDelay(pdMS_TO_TICKS(200)); entered = exchange(line, index, frame, length, ld2450cmd::kEnableConfiguration, ack, result); }
  if (!entered) return result;
  result.error.clear();

  const auto simple = [&](std::uint16_t command_word, std::uint16_t expected_answer) {
    length = ld2450cmd::build_simple(command_word, frame, sizeof frame);
    return exchange(line, index, frame, length, expected_answer, ack, result);
  };
  bool ok = true;
  bool leaves_configuration = true;  // false after a restart or a factory reset: the module restarts by itself
  const bool ld2450 = line.model == sensors::Model::kLd2450;
  switch (op) {
    case Op::kReadInfo: {
      if (line.model == sensors::Model::kLd2410s) {   // its version answer carries no status word, and it has a serial number
        length = ld2450cmd::build_simple(0x0000, frame, sizeof frame);
        if (exchange(line, index, frame, length, 0, ack, result, true) && ack.command == 0x0000) {
          const sensorid::Firmware fw = sensorid::firmware_from_ld2410s_ack(ack);
          result.firmware_known = fw.known;
          result.firmware = fw.text;
          set_line_identity(line, fw, monotonic_ms());
        } else ok = false;
        if (ok && simple(ld2450cmd::kReadSerialNumber, ld2450cmd::kReadSerialNumber)) { result.serial = sensorid::serial_from_ack(ack); set_line_serial(line, result.serial); }
        break;
      }
      if (simple(ld2450cmd::kReadFirmware, ld2450cmd::kReadFirmware)) {
        const sensorid::Firmware fw = sensorid::firmware_from_ack(ack);   // zeros and ones (some firmware does not know its own version) are "unknown", never a number
        result.firmware_known = fw.known;
        result.firmware = fw.known ? fw.text : "";
        set_line_identity(line, fw, monotonic_ms());
      } else ok = false;
      if (ok && sensorid::has_own_bluetooth(line.model)) {   // the Bluetooth address, which also tells whether the sensor's own radio is open
        length = ld2450cmd::build_read_mac(frame, sizeof frame);
        if (exchange(line, index, frame, length, ld2450cmd::kReadMac, ack, result)) {
          const sensorid::Mac mac = sensorid::mac_from_ack(ack);
          result.mac = mac.text;
          result.bluetooth = sensorid::bluetooth_text(mac.bluetooth);
          set_line_mac(line, mac);
        }
        result.error.clear();   // the address is extra: a sensor that does not answer it has still told its version
      }
      if (ld2450 && ok && simple(ld2450cmd::kQueryTrackingMode, ld2450cmd::kQueryTrackingMode)) { result.tracking_mode = ld2450cmd::tracking_mode(ack); set_line_mode(line, result.tracking_mode); }
      if (ld2450 && ok && simple(ld2450cmd::kQueryZones, ld2450cmd::kQueryZones)) result.has_zones = ld2450cmd::zones_from_ack(ack, result.zones);
      break;
    }
    case Op::kSingleTarget: ok = simple(ld2450cmd::kSingleTarget, ld2450cmd::kSingleTarget); if (ok) set_line_mode(line, 1); break;
    case Op::kMultiTarget: ok = simple(ld2450cmd::kMultiTarget, ld2450cmd::kMultiTarget); if (ok) set_line_mode(line, 2); break;
    case Op::kSetZones:
      length = ld2450cmd::build_set_zones(*zones, frame, sizeof frame);
      ok = exchange(line, index, frame, length, ld2450cmd::kSetZones, ack, result);
      break;
    case Op::kBluetooth:
      length = ld2450cmd::build_bluetooth(flag, frame, sizeof frame);
      ok = exchange(line, index, frame, length, ld2450cmd::kBluetooth, ack, result);
      break;
    case Op::kRestart: ok = simple(ld2450cmd::kRestart, ld2450cmd::kRestart); leaves_configuration = false; break;
    case Op::kFactoryReset: ok = simple(ld2450cmd::kRestoreFactory, ld2450cmd::kRestoreFactory); leaves_configuration = !ok; break;
    case Op::kSecureBluetooth: break;   // run() does this one on its own
  }
  // 2. always leave configuration mode, so the module reports again
  if (leaves_configuration) {
    const std::string error = result.error, answer = result.last_answer_hex;  // what went wrong first is what is reported
    simple(ld2450cmd::kEndConfiguration, ld2450cmd::kEndConfiguration);
    result.error = error;
    result.last_answer_hex = answer;
  }
  result.ok = ok;
  if (ok) result.error.clear();
  return result;
}

bool zone_is_empty(const ld2450cmd::Zone& zone) { return zone.x1 == 0 && zone.y1 == 0 && zone.x2 == 0 && zone.y2 == 0; }

// The LD2461 has no configuration mode: each command is a frame, and the module answers with a frame of the same command.
CommandResult run_ld2461(std::size_t index, Op op, const ld2450cmd::ZoneFilter* zones) {
  CommandResult result;
  Line& line = g_lines[index];
  std::uint8_t frame[64];
  ld2461::Frame answer;
  const auto ask = [&](std::size_t length, std::uint8_t expected) { return length != 0 && exchange_ld2461(line, index, frame, length, expected, answer, result); };
  bool ok = true;
  switch (op) {
    case Op::kReadInfo: {
      if (ask(ld2461::build_query(ld2461::kVersion, frame, sizeof frame), ld2461::kVersion)) {
        const ld2461::Version version = ld2461::version_from(answer);
        char text[48];
        std::snprintf(text, sizeof text, "%u.%u (%02u-%02u, id %08X)", version.major, version.minor, version.month, version.day, static_cast<unsigned>(version.identifier));
        result.firmware = version.ok ? text : "";
        result.firmware_known = version.ok;
        sensorid::Firmware fw;
        fw.known = version.ok;
        fw.text = result.firmware;
        set_line_identity(line, fw, monotonic_ms());
      } else ok = false;
      if (ok && ask(ld2461::build_query(ld2461::kReadReportFormat, frame, sizeof frame), ld2461::kReadReportFormat) && answer.value_length >= 1) {
        result.tracking_mode = answer.value[0];
        set_line_mode(line, result.tracking_mode);
      }
      if (ok && ask(ld2461::build_query(ld2461::kReadZones, frame, sizeof frame), ld2461::kReadZones)) {
        ld2461::Zone zone[3];
        if (ld2461::zones_from(answer, zone)) {
          result.has_zones = true;
          bool any = false, all_detect = true;
          for (std::size_t i = 0; i < 3; ++i) {
            result.zones.zones[i] = {static_cast<std::int16_t>(zone[i].x1_mm), static_cast<std::int16_t>(zone[i].y1_mm), static_cast<std::int16_t>(zone[i].x2_mm), static_cast<std::int16_t>(zone[i].y2_mm)};
            if (zone[i].set) { any = true; if (zone[i].type != 0) all_detect = false; }
          }
          result.zones.type = !any ? 0 : all_detect ? 1 : 2;   // the panel's filter types: 0 none, 1 only inside, 2 ignore inside
        }
      }
      break;
    }
    case Op::kSetZones: {
      // The panel's filter (0 none, 1 report only what is inside the zones, 2 ignore what is inside) in the module's terms: a zone of type 0 detects only
      // what is inside, a zone of type 1 ignores what is inside; "none" cancels every zone.
      for (std::uint8_t zone = 1; zone <= 3 && ok; ++zone) {
        const ld2450cmd::Zone& rect = zones->zones[zone - 1];
        if (zones->type == 0 || zone_is_empty(rect)) ok = ask(ld2461::build_cancel_zone(zone, frame, sizeof frame), ld2461::kCancelZone);
        else {
          const std::size_t length = ld2461::build_set_zone(zone, zones->type == 1 ? 0 : 1, rect.x1, rect.y1, rect.x2, rect.y2, frame, sizeof frame);
          if (length == 0) { result.error = "bad_argument"; return result; }
          ok = ask(length, ld2461::kSetZone);
        }
      }
      break;
    }
    case Op::kFactoryReset: ok = ask(ld2461::build_query(ld2461::kFactoryReset, frame, sizeof frame), ld2461::kFactoryReset); break;
    default: result.error = "unsupported"; return result;
  }
  result.ok = ok;
  if (ok) result.error.clear();
  return result;
}

// A node that wants tracks needs the LD2461 to send coordinates; the factory default is zones only. Read its format and, if it is not 1 or 3, set 3.
void ld2461_format_task(void* argument) {
  const std::size_t index = reinterpret_cast<std::size_t>(argument);
  vTaskDelay(pdMS_TO_TICKS(3000));   // the module needs a moment after power-up
  for (int attempt = 0; attempt < 5; ++attempt) {
    Line& line = g_lines[index];
    std::unique_lock<std::mutex> command(line.command_lock, std::try_to_lock);
    if (command.owns_lock()) {
      CommandResult result;
      std::uint8_t frame[32];
      ld2461::Frame answer;
      std::size_t length = ld2461::build_query(ld2461::kReadReportFormat, frame, sizeof frame);
      const bool read_ok = exchange_ld2461(line, index, frame, length, ld2461::kReadReportFormat, answer, result) && answer.value_length >= 1;
      const int format = read_ok ? answer.value[0] : 0;
      if (format == 1 || format == 3) { set_line_mode(line, format); ESP_LOGI(kTag, "sensor %u (ld2461): report format %d, coordinates on", static_cast<unsigned>(index + 1), format); break; }
      length = ld2461::build_set_format(3, frame, sizeof frame);
      if (exchange_ld2461(line, index, frame, length, ld2461::kSetReportFormat, answer, result)) { set_line_mode(line, 3); ESP_LOGI(kTag, "sensor %u (ld2461): report format set to coordinates and zones", static_cast<unsigned>(index + 1)); break; }
      ESP_LOGW(kTag, "sensor %u (ld2461): could not set the report format (%s); without coordinates it gives no tracks", static_cast<unsigned>(index + 1), result.error.c_str());
    }
    vTaskDelay(pdMS_TO_TICKS(5000));
  }
  vTaskDelete(nullptr);
}

// The sensor as the Bluetooth procedure (core/sensor_bluetooth.hpp) sees it: the command family over this port. The caller holds the sensor's command lock.
class UartLink : public btguard::Link {
 public:
  UartLink(Line& line, std::size_t index) : line_(line), index_(index) {}
  bool enter_config() override {
    std::uint8_t frame[ld2450cmd::kMaxFrame];
    const std::size_t length = ld2450cmd::build_enable_configuration(frame, sizeof frame);
    return exchange(line_, index_, frame, length, ld2450cmd::kEnableConfiguration, ack_, scratch_);
  }
  bool end_config() override {
    std::uint8_t frame[ld2450cmd::kMaxFrame];
    const std::size_t length = ld2450cmd::build_simple(ld2450cmd::kEndConfiguration, frame, sizeof frame);
    return exchange(line_, index_, frame, length, ld2450cmd::kEndConfiguration, ack_, scratch_);
  }
  bool read_mac(sensorid::Mac& out) override {
    std::uint8_t frame[ld2450cmd::kMaxFrame];
    const std::size_t length = ld2450cmd::build_read_mac(frame, sizeof frame);
    if (!exchange(line_, index_, frame, length, ld2450cmd::kReadMac, ack_, scratch_)) return false;
    out = sensorid::mac_from_ack(ack_);
    return out.known;
  }
  bool set_bluetooth(bool on) override {
    std::uint8_t frame[ld2450cmd::kMaxFrame];
    const std::size_t length = ld2450cmd::build_bluetooth(on, frame, sizeof frame);
    return exchange(line_, index_, frame, length, ld2450cmd::kBluetooth, ack_, scratch_);
  }
  bool restart() override {
    std::uint8_t frame[ld2450cmd::kMaxFrame];
    const std::size_t length = ld2450cmd::build_simple(ld2450cmd::kRestart, frame, sizeof frame);
    return exchange(line_, index_, frame, length, ld2450cmd::kRestart, ack_, scratch_);
  }
  void pause_ms(unsigned ms) override { vTaskDelay(pdMS_TO_TICKS(ms)); }
  const std::string& last_error() const { return scratch_.error; }

 private:
  Line& line_;
  std::size_t index_;
  ld2450cmd::Ack ack_;
  CommandResult scratch_;
};

// Asks an MR24HPC1 for its firmware and waits for the answer (the module speaks when it likes; it answers a question within a moment).
bool mr24_read_firmware(Line& line, std::size_t index, CommandResult& result) {
  std::uint8_t frame[16];
  const std::size_t length = presence::mr24_build_firmware_query(frame, sizeof frame);
  { std::lock_guard<std::mutex> guard(g_data_lock); line.mr24.firmware.clear(); }
  uart_write_bytes(kUarts[index], reinterpret_cast<const char*>(frame), length);
  const std::uint64_t deadline = monotonic_ms() + kAnswerTimeoutMs;
  while (monotonic_ms() < deadline) {
    vTaskDelay(pdMS_TO_TICKS(25));
    std::lock_guard<std::mutex> guard(g_data_lock);
    if (!line.mr24.firmware.empty()) {
      sensorid::Firmware fw;
      fw.known = true;
      fw.text = line.mr24.firmware;
      line.identity.firmware = fw;
      line.identity.read_at_ms = monotonic_ms() == 0 ? 1 : monotonic_ms();
      line.firmware = fw.text;
      result.firmware = fw.text;
      result.firmware_known = true;
      return true;
    }
  }
  result.error = "no_answer";
  return false;
}

}  // namespace

// What the panel once told each sensor (settings: radars[].zones and .target_mode), told to it again at every start: a module that was reset, or
// a spare one swapped in, would otherwise silently lose it. A radar with nothing set is left exactly as it is.
struct StoredCommands { int zone_type = 0; std::array<config::ZoneRect, config::kZonesPerRadar> zones{}; int target_mode = 0; int gate_min = 1, gate_max = 0, unmanned_s = 5; };
StoredCommands g_stored[3];

namespace {
// ---- the Bluetooth of the sensors themselves -------------------------------------------------------------------------------------------------------

// The state in words, for the answers.
const char* bluetooth_word(sensorid::Bluetooth state) { return sensorid::bluetooth_text(state); }

// Runs the procedure on a sensor whose command lock the caller holds.
btguard::Result bluetooth_procedure(Line& line, std::size_t index, bool closing) {
  UartLink link(line, index);
  return closing ? btguard::close(link) : btguard::check(link);
}

// What an attempt found goes into the sensor's record; the events (found open, now closed) are told outside the lock. Returns the state after.
void note_bluetooth(Line& line, std::size_t index, const btguard::Result& result, bool closing, bool manual) {
  bool new_open = false, closed_now = false;
  sensorid::Bluetooth was, now_state;
  const std::uint64_t now = monotonic_ms();
  {
    std::lock_guard<std::mutex> guard(g_data_lock);
    was = line.guard.state();
    if (manual) line.guard.allow_again();
    new_open = line.guard.record(now, result, closing);
    now_state = line.guard.state();
    if (result.mac.known || result.after != sensorid::Bluetooth::kUnknown) line.identity.mac = result.mac;
    line.identity.bluetooth = now_state;
    closed_now = was == sensorid::Bluetooth::kOpen && now_state == sensorid::Bluetooth::kClosed;
  }
  EventSink sink;
  { std::lock_guard<std::mutex> guard(g_data_lock); sink = g_event_sink; }
  const std::string model = sensors::to_text(line.model);
  if (new_open) {
    ESP_LOGW(kTag, "sensor %u (%s): its own Bluetooth was found OPEN (anybody near with the maker's phone app can read it and change its filters)", static_cast<unsigned>(index + 1), model.c_str());
    if (sink) sink(static_cast<int>(index + 1), radarevent::Kind::kSensorBluetoothOpen, model);
  }
  if (closed_now) {
    ESP_LOGI(kTag, "sensor %u (%s): its own Bluetooth is now closed", static_cast<unsigned>(index + 1), model.c_str());
    if (sink) sink(static_cast<int>(index + 1), radarevent::Kind::kSensorBluetoothClosed, model);
  }
}

// The background look at one sensor's Bluetooth: what the rule says to do now, at most one thing, never more than the limits of the guard allow.
void care_bluetooth(std::size_t index, std::uint64_t now) {
  Line& line = g_lines[index];
  if (!sensorid::has_own_bluetooth(line.model)) return;
  btguard::Action action;
  {
    std::lock_guard<std::mutex> guard(g_data_lock);
    line.guard.set_close_after_setup(g_close_bluetooth);
    action = line.guard.due(now);
  }
  if (action == btguard::Action::kNone) return;
  const bool closing = action == btguard::Action::kClose;
  btguard::Result result;
  {
    std::unique_lock<std::mutex> command(line.command_lock, std::try_to_lock);
    if (!command.owns_lock() || line.bridge) return;   // busy: next time
    result = bluetooth_procedure(line, index, closing);
  }
  note_bluetooth(line, index, result, closing, false);
}

// ---- the distance gates of an LD2412 ---------------------------------------------------------------------------------------------------------------

enum class GateResult : std::uint8_t { kMatches, kDiffers, kNoAnswer };

// Reads the gates the sensor has and, when `write` and they differ from the wanted ones, writes them and reads them back (the answer to the write is not trusted: some firmware says yes and forgets).
GateResult gates_check(Line& line, std::size_t index, const StoredCommands& want, bool write) {
  std::unique_lock<std::mutex> command(line.command_lock, std::try_to_lock);
  if (!command.owns_lock() || line.bridge) return GateResult::kNoAnswer;
  UartLink link(line, index);
  if (!link.enter_config()) { link.pause_ms(200); if (!link.enter_config()) return GateResult::kNoAnswer; }
  GateResult outcome = GateResult::kNoAnswer;
  CommandResult scratch;
  ld2450cmd::Ack ack;
  ld2450cmd::BaseParameters have;
  std::uint8_t frame[ld2450cmd::kMaxFrame];
  const auto read = [&]() {
    const std::size_t length = ld2450cmd::build_simple(ld2450cmd::kReadBaseParameters, frame, sizeof frame);
    return exchange(line, index, frame, length, ld2450cmd::kReadBaseParameters, ack, scratch) && ld2450cmd::base_parameters_from_ack(ack, have);
  };
  const auto same = [&]() { return have.nearest == want.gate_min && have.farthest == want.gate_max && have.unmanned_s == want.unmanned_s; };
  if (read()) {
    outcome = same() ? GateResult::kMatches : GateResult::kDiffers;
    if (outcome == GateResult::kDiffers && write) {
      const std::size_t length = ld2450cmd::build_ld2412_base_parameters(static_cast<std::uint8_t>(want.gate_min), static_cast<std::uint8_t>(want.gate_max), static_cast<std::uint16_t>(want.unmanned_s), have.polarity, frame, sizeof frame);
      if (length != 0) exchange(line, index, frame, length, ld2450cmd::kSetBaseParameters, ack, scratch);
      link.pause_ms(300);
      if (read()) outcome = same() ? GateResult::kMatches : GateResult::kDiffers;
      else outcome = GateResult::kNoAnswer;
    }
  }
  link.end_config();
  return outcome;
}

struct GateCare { int stage = 0; std::uint64_t applied_ms = 0; };
GateCare g_gate_care[3];

// The gates of an LD2412 that has them set in the settings: written a few seconds after start; on the firmware versions that forget them, read back ~40 s later and written once more.
void care_gates(std::size_t index, std::uint64_t now) {
  Line& line = g_lines[index];
  const StoredCommands& want = g_stored[index];
  if (line.model != sensors::Model::kLd2412 || want.gate_max == 0) return;
  GateCare& care = g_gate_care[index];
  sensorid::Ld2412Policy policy;
  {
    std::lock_guard<std::mutex> guard(g_data_lock);
    policy = sensorid::ld2412_policy(line.model, line.identity.firmware);
    if (line.identity.read_at_ms == 0 && care.stage == 0 && now < 60000) return;   // wait until the sensor has been asked who it is (or a minute went by)
  }
  const auto say = [&](const char* text) { std::lock_guard<std::mutex> guard(g_data_lock); line.gates = text; };
  if (care.stage == 0) {
    const GateResult result = gates_check(line, index, want, true);
    if (result == GateResult::kNoAnswer) return;   // tried again at the next turn
    care.applied_ms = now;
    care.stage = policy.verify_gates ? 1 : 3;
    say(result == GateResult::kMatches ? (policy.verify_gates ? "applied" : "verified") : "mismatch");
    ESP_LOGI(kTag, "sensor %u (ld2412): gates %d to %d set%s", static_cast<unsigned>(index + 1), want.gate_min, want.gate_max, policy.verify_gates ? "; they are read back in about 40 s (this firmware forgets them)" : "");
    return;
  }
  if (care.stage == 1 && now - care.applied_ms >= policy.verify_after_ms) {
    GateResult result = gates_check(line, index, want, false);
    if (result == GateResult::kNoAnswer) return;
    if (result == GateResult::kMatches) { care.stage = 3; say("verified"); return; }
    ESP_LOGW(kTag, "sensor %u (ld2412): the gates changed by themselves; writing them once more", static_cast<unsigned>(index + 1));
    result = gates_check(line, index, want, true);
    care.stage = 3;   // once is all: a sensor that keeps forgetting is told in the panel, never written to in a loop
    say(result == GateResult::kMatches ? "reapplied" : "mismatch");
    return;
  }
}

// Who each sensor is, its Bluetooth, its gates: a look every few seconds, a few tries each.
void care_task(void*) {
  vTaskDelay(pdMS_TO_TICKS(7000));   // the sensors need a moment after power-up
  unsigned tries[3] = {0, 0, 0};
  std::uint64_t next_try[3] = {0, 0, 0};
  for (;;) {
    const std::uint64_t now = monotonic_ms();
    for (std::size_t i = 0; i < 3; ++i) {
      Line& line = g_lines[i];
      if (!line.enabled || line.tx < 0 || line.bridge) continue;
      bool known;
      { std::lock_guard<std::mutex> guard(g_data_lock); known = line.identity.read_at_ms != 0; }
      if (!known && tries[i] < 5 && now >= next_try[i]) {
        const CommandResult result = run(i, Op::kReadInfo);
        ++tries[i];
        next_try[i] = now + 30000;
        if (!result.ok) ESP_LOGW(kTag, "sensor %u: could not read who it is (%s)", static_cast<unsigned>(i + 1), result.error.c_str());
      }
      care_bluetooth(i, now);
      care_gates(i, now);
    }
    vTaskDelay(pdMS_TO_TICKS(5000));
  }
}
}  // namespace

void apply_stored_task(void*) {
  vTaskDelay(pdMS_TO_TICKS(6000));   // the modules need a moment after power-up before they listen to commands
  for (std::size_t i = 0; i < 3; ++i) {
    if (!g_lines[i].enabled || g_lines[i].tx < 0) continue;
    const StoredCommands& stored = g_stored[i];
    const bool ld2450 = g_lines[i].model == sensors::Model::kLd2450;
    if (ld2450 && stored.target_mode != 0) {
      const CommandResult result = run(i, stored.target_mode == 1 ? Op::kSingleTarget : Op::kMultiTarget);
      ESP_LOGI(kTag, "sensor %u: %s targets, as stored: %s", static_cast<unsigned>(i + 1), stored.target_mode == 1 ? "one" : "up to three", result.ok ? "done" : result.error.c_str());
    }
    if (stored.zone_type != 0 && (ld2450 || g_lines[i].model == sensors::Model::kLd2461)) {
      ld2450cmd::ZoneFilter filter;
      filter.type = static_cast<std::uint16_t>(stored.zone_type);
      for (std::size_t z = 0; z < config::kZonesPerRadar; ++z) {
        const config::ZoneRect& rect = stored.zones[z];
        filter.zones[z] = {static_cast<std::int16_t>(rect.x1), static_cast<std::int16_t>(rect.y1), static_cast<std::int16_t>(rect.x2), static_cast<std::int16_t>(rect.y2)};
      }
      const CommandResult result = run(i, Op::kSetZones, false, &filter);
      ESP_LOGI(kTag, "sensor %u: detection zones (filter %d), as stored: %s", static_cast<unsigned>(i + 1), stored.zone_type, result.ok ? "done" : result.error.c_str());
    }
  }
  vTaskDelete(nullptr);
}

void start(const config::Settings& settings, Publisher publisher) {
  g_publish = std::move(publisher);
  g_node_id = settings.node_id;
  g_close_bluetooth = settings.sensor_bluetooth_off;
  g_capture.configure(settings.capture_enabled, settings.capture_frames);
  g_pet_rule.enabled = settings.perimeter.pet_immunity;
  g_pet_rule.max_distance_cm = settings.perimeter.pet_distance_cm;
  g_pet_rule.max_energy = settings.perimeter.pet_energy;
  g_reader_idle_ms = settings.reader_idle_ms;
  if (uartwake::events_enabled(g_reader_idle_ms)) {
    g_wake_set = xQueueCreateSet(3 * kUartEventQueue);
    if (g_wake_set == nullptr) ESP_LOGW(kTag, "the wake-up set could not be made; the reader task looks at the sensors every %u ms", uartwake::kPollMs);
  }
  for (std::size_t i = 0; i < 3; ++i) {
    Line& line = g_lines[i];
    const config::RadarLine& wanted = settings.radars[i];
    line.enabled = wanted.enabled && wanted.rx >= 0;
    line.rx = wanted.rx;
    line.tx = wanted.tx;
    line.name = wanted.name;
    g_stored[i] = {wanted.zone_type, wanted.zones, wanted.target_mode, wanted.gate_min, wanted.gate_max, wanted.unmanned_s};
    if (!sensors::from_text(wanted.model, line.model)) line.model = sensors::Model::kLd2450;
    if (!line.enabled) continue;
    const sensors::ModelInfo& model = sensors::info(line.model);
    if (model.tracker) g_tracks.set_max_age(static_cast<std::uint8_t>(i + 1), wanted.track_max_age_ms != 0 ? static_cast<std::uint32_t>(wanted.track_max_age_ms) : model.track_max_age_ms);
    const int baud = wanted.baud != 0 ? wanted.baud : static_cast<int>(model.default_baud);
    switch (line.model) {
      case sensors::Model::kLd2450: break;
      case sensors::Model::kLd2461: line.var = std::make_unique<armor::VarFramer>(ld2461::protocol()); break;
      case sensors::Model::kLd2410: case sensors::Model::kLd2412: case sensors::Model::kLd2410s: line.var = std::make_unique<armor::VarFramer>(presence::report_protocol()); break;
      case sensors::Model::kMr24hpc1: line.var = std::make_unique<armor::VarFramer>(presence::mr24_protocol()); break;
    }
    {
      armor::StabiliserConfig stabilising;
      if (line.model == sensors::Model::kLd2461) stabilising.gate_mm = 900;   // its positions come in steps of 0.1 m, and it may report less often
      line.stabiliser = armor::TrackStabiliser(stabilising);
      line.stabiliser.set_sensor(static_cast<std::uint8_t>(i + 1));
    }
    line.answers = xQueueCreate(6, sizeof(ld2450cmd::Ack));
    line.frame_answers = xQueueCreate(4, sizeof(ld2461::Frame));
    line.baud = static_cast<std::uint32_t>(baud);
    line.guard.set_model(line.model);
    line.guard.set_close_after_setup(settings.sensor_bluetooth_off);
    line.identity = sensorid::Identity{};
    line.identity.bluetooth = sensorid::initial_bluetooth(line.model);
    configure_uart(i, wanted.rx, wanted.tx, baud);
    ESP_LOGI(kTag, "sensor %u (%s) on UART%u at %d baud: RX GPIO %d, TX GPIO %d%s%s", static_cast<unsigned>(i + 1), model.label, static_cast<unsigned>(i), baud, wanted.rx, wanted.tx,
             model.tracker ? "" : ", device ", model.tracker ? "" : wanted.name.c_str());
  }
  nodeguard::expect_task("radar");   // the node is worth nothing without the task that reads its sensors: the guard looks for it
  xTaskCreate(reader_task, "radar", 6144, nullptr, 5, nullptr);
  xTaskCreate(apply_stored_task, "radar-stored", 4096, nullptr, 2, nullptr);
  xTaskCreate(care_task, "radar-care", 6144, nullptr, 2, nullptr);   // who each sensor is, its own Bluetooth radio, the gates of an LD2412
  for (std::size_t i = 0; i < 3; ++i) {
    if (g_lines[i].enabled && g_lines[i].model == sensors::Model::kLd2461) {
      if (g_lines[i].tx >= 0) xTaskCreate(ld2461_format_task, "ld2461-fmt", 4096, reinterpret_cast<void*>(i), 3, nullptr);
      else ESP_LOGW(kTag, "sensor %u (ld2461): TX is not wired, so the report format cannot be set: it must be coordinates already (or the sensor gives no tracks)", static_cast<unsigned>(i + 1));
    }
  }
}

void publish_presence_now() {
  std::lock_guard<std::mutex> guard(g_data_lock);
  g_republish = true;
}

bool any_fresh() {
  std::lock_guard<std::mutex> guard(g_data_lock);
  return g_tracks.any_fresh(monotonic_ms());
}

std::size_t collect_tracks(Track* out) {
  std::lock_guard<std::mutex> guard(g_data_lock);
  return g_tracks.collect(out, monotonic_ms());
}

Status status(std::size_t index) {
  Status s;
  if (index >= 3) return s;
  Line& line = g_lines[index];
  s.enabled = line.enabled;
  s.rx = line.rx;
  s.tx = line.tx;
  s.model = sensors::to_text(line.model);
  s.tracker = sensors::info(line.model).tracker;
  s.name = line.name;
  if (!line.enabled) { s.state_text = "disabled"; return s; }
  std::lock_guard<std::mutex> guard(g_data_lock);
  const std::uint8_t radar = static_cast<std::uint8_t>(index + 1);
  const armor::RadarState state = g_health.state(radar, monotonic_ms());
  const armor::RadarCounters counters = g_health.counters(radar);
  s.state = state == armor::RadarState::kReporting ? "reporting" : state == armor::RadarState::kNoData ? "no_data" : state == armor::RadarState::kGarbled ? "garbled" : "silent";
  s.state_text = g_health.describe_line(radar, monotonic_ms());
  // the MR24 reports only when something changes: a quiet room is not a silent sensor
  if (line.model == sensors::Model::kMr24hpc1 && state == armor::RadarState::kSilent && heard(line, index, monotonic_ms())) { s.state = "reporting"; s.state_text = "reporting on change"; }
  if (line.model == sensors::Model::kLd2461 && state == armor::RadarState::kReporting && line.coordinate_frames == 0) s.state_text = "reporting zones only: no coordinates (the report format must be 1 or 3)";
  s.bytes = counters.bytes;
  s.frames = counters.frames;
  s.bad_frames = counters.bad_frames;
  s.frames_per_second = line.fps;
  s.firmware = line.firmware;
  s.firmware_known = line.identity.firmware.known;
  s.serial = line.identity.serial;
  s.bluetooth = sensorid::bluetooth_text(line.identity.bluetooth);
  s.mac = line.identity.bluetooth == sensorid::Bluetooth::kOpen ? line.identity.mac.text : "";
  s.bluetooth_alert = line.guard.alert();
  s.bluetooth_found_open = line.guard.found_open();
  s.bluetooth_attempts = line.guard.attempts();
  s.bluetooth_gave_up = line.guard.gave_up();
  s.quirk = armor::radarreport::quirk_of(line.model, line.identity.firmware);
  s.gates = line.gates;
  s.pet_ignored = line.pet_ignored;
  s.bridge = line.bridge;
  if (line.bridge) { s.state = "bridge"; s.state_text = "the serial bridge has this sensor"; }
  s.tracking_mode = line.tracking_mode;
  int present = -1, distance = -1;
  presence_now(line, present, distance);
  s.present = present;
  s.distance_cm = distance;
  json::Writer w;
  switch (line.model) {
    case sensors::Model::kLd2461:
      w.begin_object().field("coordinates", line.coordinate_frames > 0);
      if (line.zones_known) {
        w.key("zones").begin_array();
        for (bool occupied : line.zone_occupied) w.boolean(occupied);
        w.end_array();
      }
      w.end_object();
      break;
    case sensors::Model::kLd2410: case sensors::Model::kLd2412:
      if (line.reading.valid) {
        w.begin_object().field("state", static_cast<int>(line.reading.state)).field("moving_cm", line.reading.moving_cm).field("moving_energy", line.reading.moving_energy)
            .field("static_cm", line.reading.static_cm).field("static_energy", line.reading.static_energy).field("calibrating", line.reading.calibrating).field("pet_ignored", static_cast<long long>(line.pet_ignored));
        if (line.reading.detection_cm >= 0) w.field("detection_cm", line.reading.detection_cm);
        w.end_object();
      }
      break;
    case sensors::Model::kLd2410s:
      if (line.reading.valid) w.begin_object().field("state", static_cast<int>(line.reading.state)).end_object();
      break;
    case sensors::Model::kMr24hpc1:
      if (line.mr24.known) w.begin_object().field("occupied", line.mr24.occupied).field("motion", line.mr24.motion).field("body_movement", line.mr24.body_movement).field("proximity", line.mr24.proximity).end_object();
      break;
    default: break;
  }
  s.detail = w.str();
  return s;
}

CommandResult run(std::size_t index, Op op, bool flag, const ld2450cmd::ZoneFilter* zones) {
  CommandResult result;
  if (index >= 3 || !g_lines[index].enabled) { result.error = "disabled"; return result; }
  Line& line = g_lines[index];
  // what each model can be told: the LD2450 everything; the LD2461 its own set; the LD2410 and LD2412 read, restart, reset and bluetooth
  bool supported = false;
  switch (line.model) {
    case sensors::Model::kLd2450: supported = true; break;
    case sensors::Model::kLd2461: supported = op == Op::kReadInfo || op == Op::kSetZones || op == Op::kFactoryReset; break;
    case sensors::Model::kLd2410: case sensors::Model::kLd2412: supported = op == Op::kReadInfo || op == Op::kRestart || op == Op::kFactoryReset || op == Op::kBluetooth || op == Op::kSecureBluetooth; break;
    case sensors::Model::kLd2410s: case sensors::Model::kMr24hpc1: supported = op == Op::kReadInfo; break;   // only to learn who they are
  }
  if (op == Op::kSecureBluetooth && !sensorid::has_own_bluetooth(line.model)) supported = false;
  if (!supported) { result.error = "unsupported"; return result; }
  if (line.tx < 0) { result.error = "no_tx"; return result; }
  if (op == Op::kSetZones && (zones == nullptr || zones->type > 2)) { result.error = "bad_argument"; return result; }
  std::unique_lock<std::mutex> command(line.command_lock, std::try_to_lock);
  if (!command.owns_lock()) { result.error = "busy"; return result; }
  if (line.bridge) { result.error = "bridge_active"; return result; }
  if (op == Op::kSecureBluetooth) {
    // close the radio of the sensor and read it back; a person asked, so another bounded round is allowed
    const btguard::Result r = bluetooth_procedure(line, index, true);
    note_bluetooth(line, index, r, true, true);
    result.mac = r.mac.text;
    result.bluetooth = bluetooth_word(r.after != sensorid::Bluetooth::kUnknown ? r.after : r.before);
    switch (r.outcome) {
      case btguard::Outcome::kClosed: case btguard::Outcome::kAlreadyClosed: result.ok = true; break;
      case btguard::Outcome::kStillOpen: result.error = "still_open"; break;
      case btguard::Outcome::kRefused: result.error = "refused"; break;
      default: result.error = "no_answer"; break;
    }
    return result;
  }
  if (op == Op::kReadInfo && line.model == sensors::Model::kMr24hpc1) {
    result.ok = mr24_read_firmware(line, index, result);
    if (result.ok) result.error.clear();
    return result;
  }
  const bool opened_by_hand = op == Op::kBluetooth && flag;
  const CommandResult answer = line.model == sensors::Model::kLd2461 ? run_ld2461(index, op, zones) : run_command_family(index, op, flag, zones);
  if (opened_by_hand && answer.ok) {   // somebody opened the radio on purpose (to use the maker's phone app): the rule waits half an hour, then closes it again
    std::lock_guard<std::mutex> guard(g_data_lock);
    line.guard.suspend_until(monotonic_ms() + 30ULL * 60ULL * 1000ULL);
  }
  return answer;
}

void set_pet_rule(const pet::Rule& rule) { std::lock_guard<std::mutex> guard(g_data_lock); g_pet_rule = rule; }

void set_close_bluetooth(bool close_after_setup) {
  std::lock_guard<std::mutex> guard(g_data_lock);
  g_close_bluetooth = close_after_setup;
  for (Line& line : g_lines) line.guard.set_close_after_setup(close_after_setup);
}

bool close_bluetooth_rule() { std::lock_guard<std::mutex> guard(g_data_lock); return g_close_bluetooth; }

void set_capture(bool enabled, int frames) { std::lock_guard<std::mutex> guard(g_data_lock); g_capture.configure(enabled, frames); }
std::string capture_text() { std::lock_guard<std::mutex> guard(g_data_lock); return g_capture.text(); }
void capture_clear() { std::lock_guard<std::mutex> guard(g_data_lock); g_capture.clear(); }

std::string capture_json() {
  json::Writer w;
  std::lock_guard<std::mutex> guard(g_data_lock);
  w.begin_object().field("enabled", g_capture.enabled()).field("capacity", static_cast<long long>(g_capture.capacity())).field("stored", static_cast<long long>(g_capture.size()))
      .field("dropped", static_cast<long long>(g_capture.dropped())).end_object();
  return w.str();
}

void set_event_sink(EventSink sink) { std::lock_guard<std::mutex> guard(g_data_lock); g_event_sink = std::move(sink); }

std::vector<radarreport::Sensor> report_sensors() {
  std::vector<radarreport::Sensor> out;
  std::lock_guard<std::mutex> guard(g_data_lock);
  const std::uint64_t now = monotonic_ms();
  for (std::size_t i = 0; i < 3; ++i) {
    const Line& line = g_lines[i];
    if (!line.enabled) continue;
    radarreport::Sensor sensor;
    sensor.sensor_id = static_cast<int>(i + 1);
    sensor.model = sensors::to_text(line.model);
    const armor::RadarState state = g_health.state(static_cast<std::uint8_t>(i + 1), now);
    sensor.state = line.bridge ? "bridge" : state == armor::RadarState::kReporting ? "reporting" : state == armor::RadarState::kNoData ? "no_data" : state == armor::RadarState::kGarbled ? "garbled" : "silent";
    if (line.model == sensors::Model::kMr24hpc1 && state == armor::RadarState::kSilent && heard(line, i, now)) sensor.state = "reporting";
    sensor.firmware_known = line.identity.firmware.known;
    sensor.firmware = line.identity.firmware.known ? line.identity.firmware.text : "";
    sensor.bluetooth = line.identity.bluetooth;
    sensor.mac = line.identity.bluetooth == sensorid::Bluetooth::kOpen ? line.identity.mac.text : "";
    sensor.bluetooth_alert = line.guard.alert();
    sensor.quirk = armor::radarreport::quirk_of(line.model, line.identity.firmware);
    out.push_back(sensor);
  }
  return out;
}

// ---- the serial bridge ------------------------------------------------------------------------------------------------------------------------------

bool bridge_begin(std::size_t index, std::uint32_t baud) {
  if (index >= 3 || !g_lines[index].enabled || g_lines[index].tx < 0) return false;
  Line& line = g_lines[index];
  {
    std::unique_lock<std::mutex> command(line.command_lock, std::try_to_lock);   // no command may be halfway; once the flag is up, none starts
    if (!command.owns_lock()) return false;
    line.bridge = true;
  }
  uart_flush_input(kUarts[index]);
  uart_set_baudrate(kUarts[index], baud);
  ESP_LOGW(kTag, "sensor %u: the serial bridge has the port at %u baud (the node does not read this sensor meanwhile)", static_cast<unsigned>(index + 1), static_cast<unsigned>(baud));
  return true;
}

std::size_t bridge_exchange(std::size_t index, const std::uint8_t* write, std::size_t write_length, std::uint8_t* out, std::size_t capacity, unsigned wait_ms) {
  if (index >= 3 || !g_lines[index].bridge) return 0;
  if (write_length > 0) uart_write_bytes(kUarts[index], reinterpret_cast<const char*>(write), write_length);
  std::size_t got = 0;
  if (capacity == 0) return 0;
  // the first byte: wait for it; the rest: what has arrived by now
  const int first = uart_read_bytes(kUarts[index], out, 1, pdMS_TO_TICKS(wait_ms));
  if (first <= 0) return 0;
  got = 1;
  std::size_t buffered = 0;
  uart_get_buffered_data_len(kUarts[index], &buffered);
  if (buffered > capacity - got) buffered = capacity - got;
  if (buffered > 0) {
    const int more = uart_read_bytes(kUarts[index], out + got, static_cast<std::uint32_t>(buffered), 0);
    if (more > 0) got += static_cast<std::size_t>(more);
  }
  return got;
}

void bridge_end(std::size_t index) {
  if (index >= 3 || !g_lines[index].bridge) return;
  Line& line = g_lines[index];
  uart_flush_input(kUarts[index]);
  uart_set_baudrate(kUarts[index], line.baud);
  {
    std::lock_guard<std::mutex> guard(g_data_lock);
    line.framer = armor::FrameFramer(armor::ld2450::protocol());
    if (line.var) line.var->reset();
    line.acks.reset();
    line.stabiliser.reset();
    line.bridge = false;
  }
  ESP_LOGI(kTag, "sensor %u: the serial bridge gave the port back (%u baud)", static_cast<unsigned>(index + 1), static_cast<unsigned>(line.baud));
}

}  // namespace armor::radar
