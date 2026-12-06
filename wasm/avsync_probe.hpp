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

inline void AppendArrivalLine(std::string& out);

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
  AppendArrivalLine(out);
}

// ---------------------------------------------------------------- v3: arrival offset
// Measures, before anything is handed to the TV, how late the test beep arrives
// in Moonlight compared with the test flash:
//  - flash = first video frame whose compressed size jumps well above the idle
//    baseline (a mostly black test page encodes to tiny frames), timed with the
//    frame's receive time;
//  - beep  = onset of loud audio in the decoded PCM (only on routes where
//    Moonlight decodes to PCM), timed with the packet's arrival time plus the
//    onset position inside the packet.
// arrival = beep time - flash time. ~ the host-side capture offset + network.
struct Arrival {
  std::mutex mutex;
  bool vInit = false;
  double vBase = 0.0;
  uint64_t lastFlashUs = 0;
  double aPeak = 0.0;
  bool aAbove = false;
  uint64_t lastBeepUs = 0;
  std::vector<uint64_t> flashes;  // unpaired
  std::vector<uint64_t> beeps;    // unpaired
  std::vector<double> ring;       // ms
  size_t pos = 0;
  uint64_t pairs = 0, nFlash = 0, nBeep = 0;
};

inline Arrival& ArrivalState() { static Arrival a; return a; }

inline void ResetArrival() {
  Arrival& a = ArrivalState();
  std::lock_guard<std::mutex> lock(a.mutex);
  a.vInit = false; a.vBase = 0.0; a.lastFlashUs = 0;
  a.aPeak = 0.0; a.aAbove = false; a.lastBeepUs = 0;
  a.flashes.clear(); a.beeps.clear(); a.ring.clear(); a.pos = 0;
  a.pairs = a.nFlash = a.nBeep = 0;
}

// Caller holds a.mutex. isBeep: the new event is a beep (else a flash).
inline void PairEvent(Arrival& a, uint64_t t, bool isBeep) {
  constexpr int64_t kMaxPairUs = 700000;
  std::vector<uint64_t>& other = isBeep ? a.flashes : a.beeps;
  std::vector<uint64_t>& mine = isBeep ? a.beeps : a.flashes;
  // forget stale unpaired events
  auto stale = [t](uint64_t x) { return t > x + 2000000; };
  other.erase(std::remove_if(other.begin(), other.end(), stale), other.end());
  mine.erase(std::remove_if(mine.begin(), mine.end(), stale), mine.end());
  int best = -1;
  int64_t bestAbs = kMaxPairUs;
  for (size_t i = 0; i < other.size(); i++) {
    const int64_t d = static_cast<int64_t>(t) - static_cast<int64_t>(other[i]);
    const int64_t ad = d < 0 ? -d : d;
    if (ad < bestAbs) { bestAbs = ad; best = static_cast<int>(i); }
  }
  if (best < 0) {
    mine.push_back(t);
    if (mine.size() > 8) mine.erase(mine.begin());
    return;
  }
  const uint64_t beepUs = isBeep ? t : other[best];
  const uint64_t flashUs = isBeep ? other[best] : t;
  other.erase(other.begin() + best);
  const double ms = (static_cast<double>(beepUs) - static_cast<double>(flashUs)) / 1000.0;
  constexpr size_t kPairs = 30;
  if (a.ring.size() < kPairs) a.ring.push_back(ms); else a.ring[a.pos] = ms;
  a.pos = (a.pos + 1) % kPairs;
  a.pairs++;
}

inline void VideoFrame(uint32_t sizeBytes, bool isIdr, uint64_t receiveUs) {
  if (isIdr || sizeBytes == 0) return;
  Arrival& a = ArrivalState();
  std::lock_guard<std::mutex> lock(a.mutex);
  const double size = static_cast<double>(sizeBytes);
  if (!a.vInit) { a.vBase = size; a.vInit = true; return; }
  const bool spike = size > 4.0 * a.vBase && size > a.vBase + 4096.0;
  if (spike) {
    if (a.lastFlashUs == 0 || receiveUs > a.lastFlashUs + 500000) {
      a.lastFlashUs = receiveUs;
      a.nFlash++;
      PairEvent(a, receiveUs, false);
    }
  } else {
    a.vBase = 0.95 * a.vBase + 0.05 * size;
  }
}

// Interleaved 16-bit PCM. arrivalUs: LiGetMicroseconds() when the packet reached the decoder.
inline void AudioPcm(const int16_t* pcm, int frames, int channels, int sampleRate, uint64_t arrivalUs) {
  if (pcm == nullptr || frames <= 0 || channels <= 0 || sampleRate <= 0) return;
  Arrival& a = ArrivalState();
  std::lock_guard<std::mutex> lock(a.mutex);
  const int block = std::max(1, sampleRate / 1000);  // 1 ms
  const int useCh = std::min(channels, 2);
  for (int start = 0; start < frames; start += block) {
    const int end = std::min(frames, start + block);
    double sum = 0.0;
    for (int f = start; f < end; f++) {
      for (int c = 0; c < useCh; c++) sum += std::fabs(static_cast<double>(pcm[f * channels + c]));
    }
    const double level = sum / static_cast<double>((end - start) * useCh);
    a.aPeak = std::max(a.aPeak * 0.9999, level);
    const double on = std::max(0.25 * a.aPeak, 200.0);
    const double off = std::max(0.08 * a.aPeak, 100.0);
    if (!a.aAbove && level > on) {
      a.aAbove = true;
      const uint64_t t = arrivalUs + static_cast<uint64_t>(1e6 * start / sampleRate);
      if (a.lastBeepUs == 0 || t > a.lastBeepUs + 300000) {
        a.lastBeepUs = t;
        a.nBeep++;
        PairEvent(a, t, true);
      }
    } else if (a.aAbove && level < off) {
      a.aAbove = false;
    }
  }
}

inline void AppendArrivalLine(std::string& out) {
  Arrival& a = ArrivalState();
  std::vector<double> copy;
  uint64_t pairs, nf, nb;
  {
    std::lock_guard<std::mutex> lock(a.mutex);
    copy = a.ring; pairs = a.pairs; nf = a.nFlash; nb = a.nBeep;
  }
  char line[192];
  if (copy.empty()) {
    snprintf(line, sizeof(line), "\nAV arrival: waiting (flashes %llu, beeps %llu)",
      static_cast<unsigned long long>(nf), static_cast<unsigned long long>(nb));
  } else {
    std::sort(copy.begin(), copy.end());
    snprintf(line, sizeof(line), "\nAV arrival: %+.1f ms [%+.0f ; %+.0f] (pairs %llu, flashes %llu, beeps %llu)",
      copy[copy.size() / 2], copy.front(), copy.back(),
      static_cast<unsigned long long>(pairs), static_cast<unsigned long long>(nf),
      static_cast<unsigned long long>(nb));
  }
  out += line;
}

}  // namespace avprobe
