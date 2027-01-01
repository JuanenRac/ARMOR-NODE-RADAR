// ARMOR-NODE-RADAR - host tests of the exact limits and of the failures of four small rules: how far the Wi-Fi signal must fall to count as a jam, when a reading looks like a pet, how many
// messages the offline ring keeps and what it does with a damaged copy, and when a radar counts as silent.
// Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>. GPL-3.0-or-later.
// Nothing here touches hardware or the clock: every value is written out in the test, so a run is the same every time.
#include <cstdint>
#include <cstdio>
#include <string>

#include "../main/core/jam_detector.hpp"
#include "../main/core/network_plan.hpp"
#include "../main/core/offline_ring.hpp"
#include "../main/core/pet_filter.hpp"
#include "../main/core/radar_health.hpp"
#include "../main/core/user_commit.hpp"

static int failures = 0;
static int checks = 0;
#define CHECK(condition)                                                              \
  do {                                                                                \
    ++checks;                                                                         \
    if (!(condition)) {                                                               \
      ++failures;                                                                     \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #condition);                \
    }                                                                                 \
  } while (0)

using namespace armor;

// ---- the jam detector -------------------------------------------------------------------------------------------------------------------------

// A detector that has settled on a baseline of exactly -50 dBm.
static jam::Detector settled(const jam::Rule& rule = jam::Rule{}) {
  jam::Detector d(rule);
  for (int i = 0; i < 10; ++i) d.feed(-50, true);
  return d;
}

static void test_jam_edges() {
  // A drop of exactly the limit is not a collapse; one decibel more is.
  jam::Detector at_limit = settled();
  CHECK(at_limit.feed(-65, true) == 0 && at_limit.feed(-65, true) == 0 && !at_limit.jammed());
  jam::Detector past_limit = settled();
  CHECK(past_limit.feed(-66, true) == 0 && past_limit.feed(-66, true) == 1 && past_limit.jammed());

  // The readings that count are -1 to -120 dBm: -120 is a reading, -121 and 0 and a positive number are not.
  jam::Detector floor_reading;
  CHECK(floor_reading.feed(-120, true) == 0 && floor_reading.known() && floor_reading.baseline_dbm() == -120.0);
  for (const int odd : {-121, 0, 5, -1000}) {
    jam::Detector none;
    CHECK(none.feed(odd, true) == 0 && !none.known());                // an up link with no reading says nothing
    jam::Detector mid = settled();
    CHECK(mid.feed(odd, true) == 0 && mid.feed(odd, true) == 0 && !mid.jammed() && mid.baseline_dbm() == -50.0);
  }

  // A link that is down is suspicious whatever number comes with it, and one that falls once and recovers is a passing car.
  jam::Detector down = settled();
  CHECK(down.feed(-40, false) == 0 && down.feed(-40, false) == 1);
  jam::Detector car = settled();
  CHECK(car.feed(-90, true) == 0 && car.feed(-50, true) == 0 && car.feed(-90, true) == 0 && !car.jammed());   // the good one in between starts the count again

  // Ending a jam needs the whole run of good samples, and one bad one in the run starts it again.
  jam::Detector run = settled();
  run.feed(-90, true);
  CHECK(run.feed(-90, true) == 1);
  CHECK(run.feed(-50, true) == 0 && run.feed(-50, true) == 0 && run.feed(-90, true) == 0 && run.jammed());
  CHECK(run.feed(-50, true) == 0 && run.feed(-50, true) == 0 && run.feed(-50, true) == -1 && !run.jammed());
  CHECK(run.feed(-50, true) == 0);                                   // the end is told once

  // The baseline does not move while the jam lasts, so the good samples after it are judged against the old level.
  jam::Detector kept = settled();
  kept.feed(-90, true); kept.feed(-90, true);
  for (int i = 0; i < 50; ++i) kept.feed(-90, true);
  CHECK(kept.jammed() && kept.baseline_dbm() == -50.0);

  // A rule can ask for one sample only, or for no wait to clear.
  jam::Rule quick;
  quick.confirm = 1; quick.clear_after = 1;
  jam::Detector fast = settled(quick);
  CHECK(fast.feed(-90, true) == 1 && fast.feed(-50, true) == -1);
}

// ---- the pet filter ---------------------------------------------------------------------------------------------------------------------------

static presence::Reading moving_reading(int distance_cm, int energy) {
  presence::Reading r;
  r.valid = true; r.present = true; r.moving = true; r.state = 1;
  r.moving_cm = distance_cm; r.moving_energy = energy; r.distance_cm = distance_cm;
  return r;
}

static void test_pet_edges() {
  pet::Rule rule;
  rule.enabled = true;   // 200 cm and energy 30 by default
  // A reading exactly at the limits is a pet; one step past either is not.
  CHECK(pet::looks_like_pet(moving_reading(200, 30), rule));
  CHECK(!pet::looks_like_pet(moving_reading(201, 30), rule));
  CHECK(!pet::looks_like_pet(moving_reading(200, 31), rule));
  CHECK(pet::looks_like_pet(moving_reading(0, 0), rule));
  // No distance (negative) is never a pet; neither is a reading that is not valid or has nobody in it.
  CHECK(!pet::looks_like_pet(moving_reading(-1, 10), rule));
  presence::Reading invalid = moving_reading(100, 10);
  invalid.valid = false;
  CHECK(!pet::looks_like_pet(invalid, rule));
  presence::Reading nobody = moving_reading(100, 10);
  nobody.present = false;
  CHECK(!pet::looks_like_pet(nobody, rule));
  // Present but with neither target flagged: nothing was measured that could tell an animal from a person.
  presence::Reading bare = moving_reading(100, 99);
  bare.moving = false;
  CHECK(!pet::looks_like_pet(bare, rule));
  // a sensor that only says "present" at a distance (LD2410S): somebody 150 cm away stays somebody
  presence::Reading only_present;
  only_present.valid = true; only_present.present = true; only_present.distance_cm = 150;
  bool was_pet = true;
  CHECK(pet::filtered(only_present, rule, was_pet).present && !was_pet);
  // A target that exists with an unknown energy is never weak, moving or stationary, and both must be weak.
  presence::Reading both = moving_reading(100, 10);
  both.stationary = true; both.static_energy = 30;
  CHECK(pet::looks_like_pet(both, rule));
  both.static_energy = 31;
  CHECK(!pet::looks_like_pet(both, rule));
  both.static_energy = -1;
  CHECK(!pet::looks_like_pet(both, rule));
  presence::Reading still = moving_reading(100, -1);
  still.moving = false; still.stationary = true; still.static_energy = 5;
  CHECK(pet::looks_like_pet(still, rule));                   // the unknown moving energy belongs to a target that is not there
  // A rule with zero limits only takes the faintest, nearest reading, and a switched-off rule takes nothing.
  pet::Rule zero;
  zero.enabled = true; zero.max_distance_cm = 0; zero.max_energy = 0;
  CHECK(pet::looks_like_pet(moving_reading(0, 0), zero) && !pet::looks_like_pet(moving_reading(1, 0), zero) && !pet::looks_like_pet(moving_reading(0, 1), zero));
  pet::Rule off;
  CHECK(!pet::looks_like_pet(moving_reading(0, 0), off));
  // The filtered reading of a pet keeps what the sensor said about its own state apart from presence, and one that is not a pet is passed on untouched.
  bool was = true;
  const presence::Reading kept = pet::filtered(moving_reading(300, 10), rule, was);
  CHECK(!was && kept.present && kept.distance_cm == 300 && kept.state == 1);
  const presence::Reading gone = pet::filtered(moving_reading(100, 10), rule, was);
  CHECK(was && !gone.present && !gone.moving && !gone.stationary && gone.state == 0 && gone.distance_cm == -1);
}

// ---- the offline ring -------------------------------------------------------------------------------------------------------------------------

static void test_ring_limits() {
  offline::Ring ring;
  // The limits of one message: 80 bytes of topic and 240 of payload fit, one more does not, and a refused message changes nothing.
  CHECK(ring.push(std::string(offline::kMaxTopic, 't'), std::string(offline::kMaxPayload, 'p')));
  CHECK(!ring.push(std::string(offline::kMaxTopic + 1, 't'), "x") && !ring.push("t", std::string(offline::kMaxPayload + 1, 'p')) && !ring.push("", "x"));
  CHECK(ring.size() == 1 && ring.dropped() == 0);
  CHECK(ring.push("t", ""));                                   // an empty payload is a message
  ring.clear();

  // Thirty messages fit; the thirty-first pushes out the oldest, which is counted once.
  for (std::size_t i = 0; i < offline::kMaxMessages; ++i) CHECK(ring.push("armor/e", std::to_string(i)));
  CHECK(ring.size() == offline::kMaxMessages && ring.dropped() == 0 && ring.front().payload == "0");
  CHECK(ring.push("armor/e", "30"));
  CHECK(ring.size() == offline::kMaxMessages && ring.dropped() == 1 && ring.front().payload == "1" && ring.at(offline::kMaxMessages - 1).payload == "30");

  // A retained message replaces the retained one with its topic, in place, and a plain one with the same topic is a new message.
  offline::Ring births;
  CHECK(births.push("armor/health/n", "a", true) && births.push("armor/health/n", "b", true) && births.size() == 1 && births.front().payload == "b");
  CHECK(births.push("armor/health/n", "c", false) && births.size() == 2);
  CHECK(births.push("armor/health/n", "d", true) && births.size() == 2 && births.at(0).payload == "d" && births.at(1).payload == "c");
  // A full ring of retained messages with one topic never grows, so a long outage cannot push events out with births.
  offline::Ring outage;
  outage.push("armor/event", "e1");
  for (int i = 0; i < 100; ++i) outage.push("armor/health/n", std::to_string(i), true);
  CHECK(outage.size() == 2 && outage.dropped() == 0 && outage.front().payload == "e1");

  // Popping an empty ring is harmless.
  offline::Ring empty;
  empty.pop_front();
  CHECK(empty.empty() && empty.size() == 0);
}

static void test_ring_damage() {
  offline::Ring ring;
  ring.push("armor/a", "one");
  ring.push("armor/b", "two", true);
  const std::string blob = ring.serialize(7);

  offline::Ring read;
  std::uint32_t generation = 0;
  CHECK(read.parse(blob, generation) && generation == 7 && read.size() == 2 && read.at(1).retained && read.at(1).topic == "armor/b");

  // Every single changed byte is caught by the magic or the checksum, and the ring that was there is left as it was.
  offline::Ring keeper;
  keeper.push("armor/keep", "me");
  for (std::size_t i = 0; i < blob.size(); ++i) {
    std::string damaged = blob;
    damaged[i] = static_cast<char>(damaged[i] ^ 0x01);
    std::uint32_t g = 99;
    CHECK(!keeper.parse(damaged, g) && g == 99 && keeper.size() == 1 && keeper.front().payload == "me");
  }
  // A blob cut at any length is refused, and so is one that is too small or too large.
  for (std::size_t cut = 0; cut < blob.size(); ++cut) {
    std::uint32_t g = 99;
    CHECK(!keeper.parse(blob.substr(0, cut), g) && keeper.size() == 1);
  }
  std::uint32_t g = 0;
  CHECK(!keeper.parse(std::string(offline::kMaxBlob + 1, 'A'), g) && !keeper.parse("", g) && keeper.size() == 1);

  // An empty ring is a valid blob and reads back empty; a count above the limit is refused even when the checksum is right.
  offline::Ring nothing;
  offline::Ring filled;
  filled.push("armor/x", "y");
  CHECK(filled.parse(nothing.serialize(3), g) && g == 3 && filled.empty());
  std::string too_many = "ARB1";
  for (int i = 0; i < 4; ++i) too_many += static_cast<char>(0);
  too_many += static_cast<char>(offline::kMaxMessages + 1);
  too_many += static_cast<char>(0);
  const std::uint32_t crc = offline::crc32(reinterpret_cast<const std::uint8_t*>(too_many.data()), too_many.size());
  for (int i = 0; i < 4; ++i) too_many += static_cast<char>((crc >> (8 * i)) & 0xFF);
  CHECK(!keeper.parse(too_many, g) && keeper.size() == 1);
}

// ---- the radar health -------------------------------------------------------------------------------------------------------------------------

static void test_radar_health_edges() {
  // Silent exactly when the wait is passed: at the limit it is still reporting.
  RadarHealth health(3000);
  health.frame_ok(1, 10000);
  CHECK(health.state(1, 10000) == RadarState::kReporting && health.state(1, 13000) == RadarState::kReporting && health.state(1, 13001) == RadarState::kSilent);
  // A frame brings it back at once, and bytes after frames do not turn it into a garbled line.
  health.bytes_received(1, 500);
  CHECK(health.state(1, 13001) == RadarState::kSilent);
  health.frame_ok(1, 14000);
  CHECK(health.state(1, 14000) == RadarState::kReporting && health.counters(1).frames == 2);
  // With no wait at all, any time after the last frame is silence.
  RadarHealth strict(0);
  strict.frame_ok(2, 5);
  CHECK(strict.state(2, 5) == RadarState::kReporting && strict.state(2, 6) == RadarState::kSilent);
  // A clock that goes back (now before the last frame) is read as no time passed, not as a huge silence from an unsigned wrap.
  RadarHealth back(3000);
  back.frame_ok(1, 50000);
  CHECK(back.state(1, 49999) == RadarState::kReporting && back.state(1, 0) == RadarState::kReporting);
  CHECK(back.state(1, 53000) == RadarState::kReporting && back.state(1, 53001) == RadarState::kSilent);
  // The counters are 32 bits and add up whole; a count of zero bytes changes nothing and a missing buffer is ignored.
  RadarHealth counts;
  counts.bytes_received(3, 0);
  CHECK(counts.state(3, 0) == RadarState::kNoData);
  counts.bytes_received(3, 4000000000u);
  counts.bytes_received(3, 200000000u);
  CHECK(counts.counters(3).bytes == static_cast<std::uint32_t>(4200000000u) && counts.state(3, 0) == RadarState::kGarbled);
  // Flat bytes need nine in ten: exactly 90 percent counts, one byte less does not.
  RadarHealth flat;
  std::uint8_t line[10] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0x42};
  flat.bytes_received(1, line, sizeof line);
  CHECK(flat.flat(1, 0));
  flat.bytes_received(1, line + 9, 1);
  CHECK(!flat.flat(1, 0));
  // Radar numbers outside 1..3 read the first radar's counters but never change anything.
  CHECK(&flat.counters(0) == &flat.counters(1) && &flat.counters(4) == &flat.counters(1) && flat.counters(255).bytes == flat.counters(1).bytes);
  flat.frame_bad(0);
  flat.frame_bad(4);
  CHECK(flat.counters(1).bad_frames == 0);
}

// ---- a sensor that repeats one frame ------------------------------------------------------------------------------------------------------------

static void test_frozen_sensor() {
  const std::uint8_t one[4] = {1, 2, 3, 4}, other[4] = {1, 2, 3, 5};
  RadarHealth health;
  const std::uint64_t five = RadarHealth::kFrozenAfterMs;
  const auto feed = [&](const std::uint8_t* frame, bool targets, std::uint64_t now) { health.frame_ok(1, now); health.frame_content(1, frame, 4, targets, now); };
  feed(one, true, 1000);
  feed(one, true, 1000 + five - 1);
  CHECK(!health.frozen(1, 1000 + five - 1));
  feed(one, true, 1000 + five);
  CHECK(health.frozen(1, 1000 + five));
  CHECK(std::string(health.describe_line(1, 1000 + five)).rfind("frozen", 0) == 0 && health.state(1, 1000 + five) == RadarState::kReporting);
  feed(other, true, 1100 + five);     // it measures again
  CHECK(!health.frozen(1, 1100 + five));
  // an empty area repeats itself and says nothing
  feed(one, false, 2000 + five);
  feed(one, false, 2000 + 3 * five);
  CHECK(!health.frozen(1, 2000 + 3 * five));
  // a silent sensor is silent, not frozen
  feed(one, true, 3000 + 3 * five);
  CHECK(!health.frozen(1, 3000 + 5 * five));
}

// ---- a change of users that cannot be written --------------------------------------------------------------------------------------------------

static void test_users_that_cannot_be_written() {
  const auth::Hasher hasher = [](std::string_view password, std::string_view salt) { return std::string(password) + std::string(salt); };
  auth::UserStore users;
  const auto works = [] { return true; };
  const auto fails = [] { return false; };
  CHECK(auth::commit(users, [&](auth::UserStore& u) { return u.add("admin", "first-password-1", auth::Role::kAdmin, "s", hasher); }, works) == auth::Result::kOk);
  CHECK(auth::commit(users, [&](auth::UserStore& u) { return u.add("guest", "guest-password-1", auth::Role::kViewer, "s", hasher); }, works) == auth::Result::kOk);
  const std::string before = users.to_json();
  CHECK(auth::commit(users, [&](auth::UserStore& u) { return u.add("other", "other-password-1", auth::Role::kViewer, "s", hasher); }, fails) == auth::Result::kStorage);
  CHECK(auth::commit(users, [&](auth::UserStore& u) { return u.set_password("guest", "new-password-22", "t", hasher); }, fails) == auth::Result::kStorage);
  CHECK(auth::commit(users, [&](auth::UserStore& u) { return u.set_role("guest", auth::Role::kAdmin); }, fails) == auth::Result::kStorage);
  CHECK(auth::commit(users, [&](auth::UserStore& u) { return u.remove("guest"); }, fails) == auth::Result::kStorage);
  CHECK(users.to_json() == before);
  bool written = false;
  CHECK(auth::commit(users, [&](auth::UserStore& u) { return u.remove("admin"); }, [&] { written = true; return true; }) == auth::Result::kLastAdmin && !written);
}

// ---- the fixed fields of the Wi-Fi driver -------------------------------------------------------------------------------------------------------

static void test_wifi_fields() {
  const std::string name(32, 'n'), key(64, 'f');
  std::uint8_t ssid[32] = {}, password[64] = {};
  netplan::copy_field(ssid, name);
  netplan::copy_field(password, key);
  CHECK(std::string(reinterpret_cast<const char*>(ssid), 32) == name);
  CHECK(std::string(reinterpret_cast<const char*>(password), 64) == key);
  std::uint8_t short_one[32] = {};
  netplan::copy_field(short_one, "yard");
  CHECK(std::string(reinterpret_cast<const char*>(short_one)) == "yard");
}

int main() {
  test_frozen_sensor();
  test_users_that_cannot_be_written();
  test_wifi_fields();
  test_jam_edges();
  test_pet_edges();
  test_ring_limits();
  test_ring_damage();
  test_radar_health_edges();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
