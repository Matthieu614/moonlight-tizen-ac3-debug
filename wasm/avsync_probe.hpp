// AV sync probe (diagnostic build only, not intended for upstream).
//
// For every packet handed to EMSS we record  offset = PTS - receive time.
// Audio heard at media time p was received at p - offA, the picture shown at
// p was received at p - offV, so the audio content is late by
//     skew = offA - offV
// relative to the video, before the TV adds its own pipeline latency.
// If skew is ~0, the lag measured by the camera comes from the TV/EMSS side.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <atomic>
#include <mutex>
#include <vector>

#include <Limelight.h>
#include <string>

namespace avprobe {

constexpr size_t kWindow = 120;  // ~2 s of video frames, ~0.6-1.2 s of audio packets

struct Track {
  std::mutex mutex;
  std::vector<double> ring;
  size_t pos = 0;
  uint64_t count = 0;
  double first = 0.0;
};

inline Track& AudioTrack() { static Track t; return t; }
inline Track& QueueTrack() { static Track t; return t; }  // Moonlight's own estimate of audio queued ahead
inline std::atomic<uint64_t>& Drops() { static std::atomic<uint64_t> v{0}; return v; }
inline std::atomic<uint32_t>& AudioInits() { static std::atomic<uint32_t> v{0}; return v; }
inline Track& VideoTrack() { static Track t; return t; }

inline void Reset(Track& t) {
  std::lock_guard<std::mutex> lock(t.mutex);
  t.ring.clear();
  t.pos = 0;
  t.count = 0;
  t.first = 0.0;
}

// ptsSeconds: PTS given to EMSS; receiveUs: LiGetMicroseconds() clock.
inline void Record(Track& t, double ptsSeconds, uint64_t receiveUs) {
  const double offset = ptsSeconds - static_cast<double>(receiveUs) / 1e6;
  std::lock_guard<std::mutex> lock(t.mutex);
  if (t.ring.size() < kWindow) {
    t.ring.push_back(offset);
  } else {
    t.ring[t.pos] = offset;
  }
  t.pos = (t.pos + 1) % kWindow;
  if (t.count == 0) t.first = offset;
  t.count++;
}

inline void RecordAudio(double ptsSeconds) { Record(AudioTrack(), ptsSeconds, LiGetMicroseconds()); }
inline void RecordVideo(double ptsSeconds, uint64_t receiveUs) { Record(VideoTrack(), ptsSeconds, receiveUs); }

// queueSeconds = estimated audio end - elapsed time since first append.
inline void RecordQueue(double queueSeconds) { Record(QueueTrack(), queueSeconds, 0); }
inline void CountDrop() { Drops().fetch_add(1, std::memory_order_relaxed); }

struct Summary {
  bool valid = false;
  double median = 0.0;
  double first = 0.0;
  uint64_t count = 0;
};

inline Summary Summarize(Track& t) {
  Summary s;
  std::vector<double> copy;
  {
    std::lock_guard<std::mutex> lock(t.mutex);
    if (t.ring.empty()) return s;
    copy = t.ring;
    s.first = t.first;
    s.count = t.count;
  }
  std::nth_element(copy.begin(), copy.begin() + copy.size() / 2, copy.end());
  s.median = copy[copy.size() / 2];
  s.valid = true;
  return s;
}

// Appends one overlay line. Values are relative, so the absolute clock origin cancels out.
inline void AppendOverlayLine(std::string& out) {
  const Summary a = Summarize(AudioTrack());
  const Summary v = Summarize(VideoTrack());
  char line[192];
  if (!a.valid || !v.valid) {
    snprintf(line, sizeof(line), "\nAV probe: waiting (audio n=%llu, video n=%llu)",
      static_cast<unsigned long long>(a.count), static_cast<unsigned long long>(v.count));
  } else {
    snprintf(line, sizeof(line),
      "\nAV probe: %+.1f ms (start %+.1f ms, n=%llu/%llu)",
      (a.median - v.median) * 1000.0,
      (a.first - v.first) * 1000.0,
      static_cast<unsigned long long>(a.count), static_cast<unsigned long long>(v.count));
  }
  out += line;

  Track& q = QueueTrack();
  double qMax = 0.0;
  {
    std::lock_guard<std::mutex> lock(q.mutex);
    for (double v : q.ring) qMax = std::max(qMax, v);
  }
  const Summary qs = Summarize(q);
  snprintf(line, sizeof(line), "\nAV queue: %.0f ms (max %.0f ms, drops %llu, audio inits %u)",
    qs.valid ? qs.median * 1000.0 : 0.0, qMax * 1000.0,
    static_cast<unsigned long long>(Drops().load(std::memory_order_relaxed)),
    AudioInits().load(std::memory_order_relaxed));
  out += line;
}

}  // namespace avprobe
