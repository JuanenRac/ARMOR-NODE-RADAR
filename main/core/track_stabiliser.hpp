// ARMOR-NODE-RADAR - stable track identities for a radar whose slots are not identities.
// Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>. GPL-3.0-or-later.
//
// A radar reports "target in slot 1, slot 2, slot 3", and nothing says that slot 1 is the same person from one frame to the next: when a target
// is lost for a frame the others may change slot, and the slot number the node used to send as the track id then jumped from one person to another.
// The server counts and times targets by track id (dwell before an alarm, the target counted once), so an identity that jumps costs alarms.
//
// This keeps its own tracks. Each frame, every detection is matched to the nearest existing track within a gate (greedy, nearest pair first);
// a matched track keeps its id and its position is smoothed a little; a detection nobody claims starts a new track with the next id; a track that
// is not matched is kept for a few frames (and still reported for the first ones, so one lost frame does not make a target flicker) and then dropped.
// A silence longer than `reset_after_ms` forgets everything, as a radar that was off knows nothing about who was where.
// Ids run 1 to 255 and wrap, skipping 0 (the contract wants a positive id). Nothing here decides who is a person: it only keeps a name attached.
//
// A track also keeps its own velocity (constant velocity, in millimetres per frame, an average of the last displacements) and is looked for where that motion puts it:
// two people who cross keep their names where the plain nearest-pair rule swaps them. This is the useful half of a constant-velocity Kalman filter (the prediction used
// for the association) in integer arithmetic; the measurement update stays the fixed smoothing above, which cannot be poisoned by one odd measurement because every value
// here is an integer already inside the range the decoders allow, and all the sums are 64 bit (a squared distance of two 16 bit coordinates does not fit 32 bits).
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

#include "../radar_tracks.hpp"

namespace armor {

struct StabiliserConfig {
  int gate_mm = 600;                // how far a target may move between two frames and still be the same one (10 frames per second: 6 m/s)
  int gate_growth_mm = 200;         // the gate grows by this for every frame a track was missed, up to twice the gate
  int smoothing_percent = 60;       // how much of the new position is taken: 100 = raw, lower = calmer
  unsigned max_missed = 5;          // frames a track survives without a detection
  unsigned coast_reported = 2;      // of those, the first frames it is still reported at its last position
  std::uint32_t reset_after_ms = 1000;
  bool predict = true;              // a target is looked for where its own motion puts it (constant velocity), not only where it was seen last
};

class TrackStabiliser {
 public:
  explicit TrackStabiliser(const StabiliserConfig& config = StabiliserConfig{}) : config_(config) {}

  // The detections of one frame in, the stable tracks out (`out` must hold kTracksPerRadar entries). Returns how many were written.
  std::size_t update(const Track* detections, std::size_t count, std::uint64_t now_ms, Track* out) {
    if (seen_ && now_ms - last_ms_ > config_.reset_after_ms) reset();
    seen_ = true;
    last_ms_ = now_ms;
    if (count > kTracksPerRadar) count = kTracksPerRadar;

    // 1. every (track, detection) pair inside the track's gate, nearest first
    struct Pair { std::size_t track, detection; std::int64_t distance2; };
    Pair pairs[kTracksPerRadar * kTracksPerRadar];
    std::size_t pair_count = 0;
    for (std::size_t t = 0; t < kTracksPerRadar; ++t) {
      if (!tracks_[t].used) continue;
      const std::int64_t gate = gate_of(tracks_[t]);
      for (std::size_t d = 0; d < count; ++d) {
        const std::int64_t dx = detections[d].x_mm - expected_x(tracks_[t]), dy = detections[d].y_mm - expected_y(tracks_[t]);
        const std::int64_t distance2 = dx * dx + dy * dy;
        if (distance2 <= gate * gate) pairs[pair_count++] = Pair{t, d, distance2};
      }
    }
    for (std::size_t i = 1; i < pair_count; ++i) {   // insertion sort: at most 25 pairs
      const Pair key = pairs[i];
      std::size_t j = i;
      while (j > 0 && pairs[j - 1].distance2 > key.distance2) { pairs[j] = pairs[j - 1]; --j; }
      pairs[j] = key;
    }
    // 2. the nearest pair first, each track and each detection used once
    bool track_taken[kTracksPerRadar] = {};
    bool detection_taken[kTracksPerRadar] = {};
    bool fresh[kTracksPerRadar] = {};
    for (std::size_t i = 0; i < pair_count; ++i) {
      const Pair& p = pairs[i];
      if (track_taken[p.track] || detection_taken[p.detection]) continue;
      track_taken[p.track] = detection_taken[p.detection] = true;
      Slot& slot = tracks_[p.track];
      const std::int64_t before_x = slot.x, before_y = slot.y;
      slot.x += (detections[p.detection].x_mm - slot.x) * config_.smoothing_percent / 100;
      slot.y += (detections[p.detection].y_mm - slot.y) * config_.smoothing_percent / 100;
      // the velocity: the average of what it was and the displacement this frame took (per frame, so a missed frame counts for its own length)
      slot.vx = (slot.vx + (slot.x - before_x) / static_cast<std::int64_t>(slot.missed + 1)) / 2;
      slot.vy = (slot.vy + (slot.y - before_y) / static_cast<std::int64_t>(slot.missed + 1)) / 2;
      slot.speed = detections[p.detection].speed_mm_s;
      slot.missed = 0;
      fresh[p.track] = true;
    }
    // 3. a track that found nothing ages; the ones too old go
    for (std::size_t t = 0; t < kTracksPerRadar; ++t) {
      if (!tracks_[t].used || track_taken[t]) continue;
      if (++tracks_[t].missed > config_.max_missed) tracks_[t].used = false;
    }
    // 4. a detection nobody claimed is a new track (a free slot, or the one that has been missing longest)
    for (std::size_t d = 0; d < count; ++d) {
      if (detection_taken[d]) continue;
      std::size_t chosen = kTracksPerRadar;
      for (std::size_t t = 0; t < kTracksPerRadar; ++t) if (!tracks_[t].used) { chosen = t; break; }
      if (chosen == kTracksPerRadar) {
        unsigned worst = 0;
        for (std::size_t t = 0; t < kTracksPerRadar; ++t) if (!fresh[t] && tracks_[t].missed >= worst) { worst = tracks_[t].missed; chosen = t; }
      }
      if (chosen == kTracksPerRadar) continue;   // every slot was matched this frame: nothing to give up
      Slot& slot = tracks_[chosen];
      slot = Slot{};
      slot.id = free_id();
      slot.used = true;
      slot.x = detections[d].x_mm;
      slot.y = detections[d].y_mm;
      slot.vx = slot.vy = 0;
      slot.speed = detections[d].speed_mm_s;
      fresh[chosen] = true;
      sensor_ = detections[d].sensor_id;
    }
    // 5. what is reported: the tracks seen now, and the ones only just lost
    std::size_t written = 0;
    for (std::size_t t = 0; t < kTracksPerRadar; ++t) {
      const Slot& slot = tracks_[t];
      if (!slot.used || (!fresh[t] && slot.missed > config_.coast_reported)) continue;
      out[written++] = Track{sensor_, slot.id, static_cast<std::int16_t>(slot.x), static_cast<std::int16_t>(slot.y), fresh[t] ? slot.speed : static_cast<std::int16_t>(0)};
    }
    return written;
  }

  // The radar id that goes on the tracks (a stabiliser serves one radar).
  void set_sensor(std::uint8_t sensor_id) { sensor_ = sensor_id; }

  void reset() {
    for (Slot& slot : tracks_) slot = Slot{};
    seen_ = false;
  }

 private:
  struct Slot {
    bool used = false;
    std::uint8_t id = 0;
    std::int64_t x = 0, y = 0;
    std::int64_t vx = 0, vy = 0;   // millimetres per frame
    std::int16_t speed = 0;
    unsigned missed = 0;
  };
  // The next id that no live track is wearing: after the wrap at 255 a long lived track still has its own, and two targets must never share one.
  // There are far fewer slots than ids, so one is always found.
  std::uint8_t free_id() {
    for (;;) {
      const std::uint8_t id = next_id_;
      next_id_ = next_id_ == 255 ? 1 : static_cast<std::uint8_t>(next_id_ + 1);
      bool worn = false;
      for (const Slot& slot : tracks_) worn = worn || (slot.used && slot.id == id);
      if (!worn) return id;
    }
  }
  std::int64_t gate_of(const Slot& slot) const {
    std::int64_t gate = config_.gate_mm + static_cast<std::int64_t>(slot.missed) * config_.gate_growth_mm;
    return gate > 2 * static_cast<std::int64_t>(config_.gate_mm) ? 2 * static_cast<std::int64_t>(config_.gate_mm) : gate;
  }
  // Where the track is expected to be in the next frame: its last position plus its motion (never more than a third of the gate away from where it was seen, so a wrong velocity
  // cannot lose the target, and never when prediction is off).
  std::int64_t expected_x(const Slot& slot) const { return slot.x + shifted(slot.vx, slot.missed); }
  std::int64_t expected_y(const Slot& slot) const { return slot.y + shifted(slot.vy, slot.missed); }
  std::int64_t shifted(std::int64_t per_frame, unsigned missed) const {
    if (!config_.predict) return 0;
    const std::int64_t limit = config_.gate_mm / 3;
    const std::int64_t value = per_frame * static_cast<std::int64_t>(missed + 1);
    return value > limit ? limit : value < -limit ? -limit : value;
  }

  StabiliserConfig config_;
  std::array<Slot, kTracksPerRadar> tracks_{};
  std::uint8_t next_id_ = 1;
  std::uint8_t sensor_ = 1;
  std::uint64_t last_ms_ = 0;
  bool seen_ = false;
};

}  // namespace armor
