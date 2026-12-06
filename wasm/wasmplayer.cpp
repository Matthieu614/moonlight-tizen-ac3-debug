#include "moonlight_wasm.hpp"
#include "video_texture_renderer.hpp"

#include <cmath>
#include <algorithm>

#include <condition_variable>
#include <chrono>
#include <functional>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>
#include <mutex>

#include <emscripten.h>

#include <h264_stream.h>

#include <assert.h>
#include <pthread.h>
#include <unistd.h>

#include "samsung/wasm/elementary_audio_track_config.h"
#include "samsung/wasm/emss_version_info.h"
#include "samsung/wasm/elementary_media_packet.h"
#include "samsung/wasm/elementary_video_track_config.h"
#include "samsung/html/html_media_element_listener.h"
#include "samsung/wasm/operation_result.h"
#include "samsung/wasm/tizen_tv_api_info.h"

#define INITIAL_DECODE_BUFFER_LEN 1024 * 1024
#define MAX_SPS_EXTRA_SIZE 32

using std::chrono_literals::operator""s;
using std::chrono_literals::operator""ms;
using EmssReadyState = samsung::wasm::ElementaryMediaStreamSource::ReadyState;
using EmssOperationResult = samsung::wasm::OperationResult;
using EmssAsyncResult = samsung::wasm::OperationResult;
using HTMLAsyncResult = samsung::wasm::OperationResult;
using TimeStamp = samsung::wasm::Seconds;

static constexpr TimeStamp kFrameTimeMargin = 0.5ms;
static constexpr TimeStamp kPacingSpinTime = 1ms;
static constexpr TimeStamp kTimeWindow = 1s;
static constexpr uint32_t kSampleRate = 48000;

// Codec identifiers describe the ElementaryAudioTrack successfully registered with EMSS.
static constexpr int kAudioTrackCodecUnknown = 0;
static constexpr int kAudioTrackCodecPcm = 1;
static constexpr int kAudioTrackCodecOpus = 2;
static constexpr int kAudioTrackCodecAc3 = 3;
static constexpr int kAudioTrackCodecEac3 = 4;

// Maximum time to wait for a stage of media pipeline setup.
static constexpr std::chrono::milliseconds kMediaSetupTimeout{5000};

static uint32_t s_VideoFormat = 0;
static std::string s_H264LevelName;
static uint32_t s_Width = 0;
static uint32_t s_Height = 0;
static uint32_t s_Framerate = 0;

// H.264 level limits from Annex A (macroblocks per frame and per second).
// Select the lowest level that can describe the requested stream dimensions and frame rate.
struct H264LevelLimit {
  uint8_t levelIdc;
  uint32_t maxFrameSizeMbs;
  uint32_t maxMacroblocksPerSecond;
  const char* name;
};

static constexpr H264LevelLimit kH264LevelLimits[] = {
  { 10, 99, 1485, "1.0" },
  { 11, 396, 3000, "1.1" },
  { 12, 396, 6000, "1.2" },
  { 13, 396, 11880, "1.3" },
  { 20, 396, 11880, "2.0" },
  { 21, 792, 19800, "2.1" },
  { 22, 1620, 20250, "2.2" },
  { 30, 1620, 40500, "3.0" },
  { 31, 3600, 108000, "3.1" },
  { 32, 5120, 216000, "3.2" },
  { 40, 8192, 245760, "4.0" },
  { 41, 8192, 245760, "4.1" },
  { 42, 8704, 522240, "4.2" },
  { 50, 22080, 589824, "5.0" },
  { 51, 36864, 983040, "5.1" },
  { 52, 36864, 2073600, "5.2" },
  { 60, 139264, 4177920, "6.0" },
  { 61, 139264, 8355840, "6.1" },
  { 62, 139264, 16711680, "6.2" },
};

static const H264LevelLimit* SelectH264Level(int width, int height, int frameRate) {
  if (width <= 0 || height <= 0 || frameRate <= 0) {
    return nullptr;
  }

  const uint64_t widthMbs = (static_cast<uint64_t>(width) + 15) / 16;
  const uint64_t heightMbs = (static_cast<uint64_t>(height) + 15) / 16;
  const uint64_t frameSizeMbs = widthMbs * heightMbs;
  const uint64_t maxUint64 = std::numeric_limits<uint64_t>::max();
  if (frameSizeMbs > maxUint64 / static_cast<uint64_t>(frameRate)) {
    return nullptr;
  }
  const uint64_t macroblocksPerSecond = frameSizeMbs * static_cast<uint64_t>(frameRate);

  for (const auto& level : kH264LevelLimits) {
    // Automatic selection is limited to the practical TV range: Level 3.1 through 5.2.
    // Keep the full table intact because manual overrides may still select other levels.
    if (level.levelIdc < 31 || level.levelIdc > 52) {
      continue;
    }

    const uint64_t maxDimensionSquared = static_cast<uint64_t>(level.maxFrameSizeMbs) * 8;
    if (frameSizeMbs <= level.maxFrameSizeMbs &&
        widthMbs * widthMbs <= maxDimensionSquared &&
        heightMbs * heightMbs <= maxDimensionSquared &&
        macroblocksPerSecond <= level.maxMacroblocksPerSecond) {
      return &level;
    }
  }

  return nullptr;
}


static const H264LevelLimit* FindH264Level(const std::string& levelName) {
  for (const auto& level : kH264LevelLimits) {
    std::string levelId = level.name;
    for (char& character : levelId) {
      if (character == '.') character = '_';
    }
    // Accept both the new transport-safe identifier and legacy dotted preferences.
    if (levelId == levelName || level.name == levelName) {
      return &level;
    }
  }
  return nullptr;
}

static std::vector<unsigned char> s_DecodeBuffer;

// HDR SEI messages persist within a HEVC coded video sequence. Track them so
// the fallback is not repeated when the original stream already supplied them.
static bool s_HevcMdcvAvailable = false;
static bool s_HevcCllAvailable = false;
static bool s_HevcHdrSeiInspectionFailed = false;
static bool s_HdrMetadataFallbackStatusLogged = false;
static bool s_HdrMetadataFallbackInspectionWarningLogged = false;

struct HevcHdrMetadataFallbackResult {
  bool inspected;
  bool mdcvAvailable;
  bool cllAvailable;
  bool insertedMdcv;
  bool insertedCll;
};

static bool FindAnnexBStartCode(
  const std::vector<unsigned char>& data,
  size_t dataLength,
  size_t searchFrom,
  size_t& startOffset,
  size_t& startCodeLength
) {
  if (dataLength > data.size()) {
    return false;
  }

  for (size_t i = searchFrom; i + 3 <= dataLength; ++i) {
    if (data[i] != 0 || data[i + 1] != 0) {
      continue;
    }

    if (i + 4 <= dataLength && data[i + 2] == 0 && data[i + 3] == 1) {
      startOffset = i;
      startCodeLength = 4;
      return true;
    }

    if (data[i + 2] == 1) {
      startOffset = i;
      startCodeLength = 3;
      return true;
    }
  }

  return false;
}

static bool ParseHevcSeiNal(
  const unsigned char* nal,
  size_t nalLength,
  bool& hasMdcv,
  bool& hasCll
) {
  if (nalLength < 3) {
    return false;
  }

  const unsigned int nalUnitType = (nal[0] >> 1) & 0x3F;
  if (nalUnitType != 39 && nalUnitType != 40) {
    return false;
  }

  // Convert the SEI payload from EBSP to RBSP.
  std::vector<unsigned char> rbsp;
  rbsp.reserve(nalLength - 2);
  unsigned int zeroCount = 0;

  for (size_t i = 2; i < nalLength; ++i) {
    const unsigned char value = nal[i];
    if (zeroCount >= 2 && value == 0x03 &&
        i + 1 < nalLength && nal[i + 1] <= 0x03) {
      zeroCount = 0;
      continue;
    }

    rbsp.push_back(value);
    zeroCount = value == 0 ? zeroCount + 1 : 0;
  }

  // Annex-B trailing_zero_8bits may follow rbsp_trailing_bits.
  while (!rbsp.empty() && rbsp.back() == 0) {
    rbsp.pop_back();
  }

  if (rbsp.empty() || rbsp.back() != 0x80) {
    return false;
  }

  const size_t payloadEnd = rbsp.size() - 1;
  size_t position = 0;

  const auto readSeiValue = [&rbsp, payloadEnd](
    size_t& cursor,
    size_t& value
  ) -> bool {
    value = 0;
    while (cursor < payloadEnd) {
      const unsigned int byteValue = rbsp[cursor++];
      if (value > std::numeric_limits<size_t>::max() - byteValue) {
        return false;
      }
      value += byteValue;
      if (byteValue != 0xFF) {
        return true;
      }
    }
    return false;
  };

  while (position < payloadEnd) {
    size_t payloadType = 0;
    size_t payloadSize = 0;
    if (!readSeiValue(position, payloadType) ||
        !readSeiValue(position, payloadSize) ||
        payloadSize > payloadEnd - position) {
      return false;
    }

    // HEVC SEI types corresponding to FFmpeg's mastering-display and
    // content-light AVFrame side data.
    if (payloadType == 137 && payloadSize >= 24) {
      hasMdcv = true;
    } else if (payloadType == 144 && payloadSize >= 4) {
      hasCll = true;
    }

    position += payloadSize;
  }

  return position == payloadEnd;
}

static void AppendSeiValue(std::vector<unsigned char>& rbsp, size_t value) {
  while (value >= 0xFF) {
    rbsp.push_back(0xFF);
    value -= 0xFF;
  }
  rbsp.push_back(static_cast<unsigned char>(value));
}


static void AppendBigEndian16(std::vector<unsigned char>& buffer, uint16_t value) {
  buffer.push_back(static_cast<unsigned char>(value >> 8));
  buffer.push_back(static_cast<unsigned char>(value));
}

static void AppendBigEndian32(std::vector<unsigned char>& buffer, uint32_t value) {
  buffer.push_back(static_cast<unsigned char>(value >> 24));
  buffer.push_back(static_cast<unsigned char>(value >> 16));
  buffer.push_back(static_cast<unsigned char>(value >> 8));
  buffer.push_back(static_cast<unsigned char>(value));
}

static std::vector<unsigned char> BuildHevcHdrSeiNal(
  const SS_HDR_METADATA& metadata,
  bool addMdcv,
  bool addCll
) {
  std::vector<unsigned char> rbsp;

  if (addMdcv) {
    // mastering_display_colour_volume (payloadType 137), 24-byte payload.
    AppendSeiValue(rbsp, 137);
    AppendSeiValue(rbsp, 24);

    // SS_HDR_METADATA stores RGB order; the HEVC MDCV SEI uses G, B, R.
    static const size_t kHevcPrimaryOrder[] = { 1, 2, 0 };
    for (const size_t index : kHevcPrimaryOrder) {
      AppendBigEndian16(rbsp, metadata.displayPrimaries[index].x);
      AppendBigEndian16(rbsp, metadata.displayPrimaries[index].y);
    }

    AppendBigEndian16(rbsp, metadata.whitePoint.x);
    AppendBigEndian16(rbsp, metadata.whitePoint.y);
    AppendBigEndian32(rbsp, metadata.maxDisplayLuminance);
    AppendBigEndian32(rbsp, metadata.minDisplayLuminance);
  }

  if (addCll) {
    // content_light_level_info (payloadType 144), 4-byte payload.
    AppendSeiValue(rbsp, 144);
    AppendSeiValue(rbsp, 4);
    AppendBigEndian16(rbsp, metadata.maxContentLightLevel);
    AppendBigEndian16(rbsp, metadata.maxFrameAverageLightLevel);
  }

  rbsp.push_back(0x80); // rbsp_trailing_bits

  // Annex-B prefix SEI NAL: type 39, layer_id 0, temporal_id_plus1 1.
  std::vector<unsigned char> nal = { 0x00, 0x00, 0x00, 0x01, 0x4E, 0x01 };
  unsigned int zeroCount = 0;
  for (const unsigned char value : rbsp) {
    if (zeroCount >= 2 && value <= 0x03) {
      nal.push_back(0x03);
      zeroCount = 0;
    }
    nal.push_back(value);
    zeroCount = value == 0 ? zeroCount + 1 : 0;
  }

  return nal;
}

static HevcHdrMetadataFallbackResult ApplyHevcHdrMetadataFallback(
  std::vector<unsigned char>& data,
  size_t& dataLength,
  const SS_HDR_METADATA& metadata,
  bool isIdr
) {
  HevcHdrMetadataFallbackResult result = { false, false, false, false, false };

  if (isIdr) {
    s_HevcMdcvAvailable = false;
    s_HevcCllAvailable = false;
    s_HevcHdrSeiInspectionFailed = false;
  }

  if (s_HevcHdrSeiInspectionFailed) {
    return result;
  }

  if (dataLength == 0 || dataLength > data.size()) {
    s_HevcHdrSeiInspectionFailed = true;
    return result;
  }

  size_t firstStartCodeOffset = 0;
  size_t firstStartCodeLength = 0;
  if (!FindAnnexBStartCode(data, dataLength, 0, firstStartCodeOffset, firstStartCodeLength)) {
    s_HevcHdrSeiInspectionFailed = true;
    return result;
  }

  bool foundMdcvInAccessUnit = false;
  bool foundCllInAccessUnit = false;
  size_t firstVclStartCodeOffset = std::numeric_limits<size_t>::max();
  size_t searchFrom = firstStartCodeOffset;

  while (searchFrom < dataLength) {
    size_t startCodeOffset = 0;
    size_t startCodeLength = 0;
    if (!FindAnnexBStartCode(data, dataLength, searchFrom, startCodeOffset, startCodeLength)) {
      break;
    }

    const size_t nalOffset = startCodeOffset + startCodeLength;
    if (nalOffset + 2 > dataLength) {
      s_HevcHdrSeiInspectionFailed = true;
      return result;
    }

    size_t nextStartCodeOffset = 0;
    size_t nextStartCodeLength = 0;
    const bool hasNextNal = FindAnnexBStartCode(
      data, dataLength, nalOffset + 2,
      nextStartCodeOffset, nextStartCodeLength);
    const size_t nalEnd = hasNextNal ? nextStartCodeOffset : dataLength;
    if (nalEnd < nalOffset + 2) {
      s_HevcHdrSeiInspectionFailed = true;
      return result;
    }

    const unsigned int nalUnitType = (data[nalOffset] >> 1) & 0x3F;

    if (nalUnitType == 39 || nalUnitType == 40) {
      if (!ParseHevcSeiNal(
            data.data() + nalOffset,
            nalEnd - nalOffset,
            foundMdcvInAccessUnit,
            foundCllInAccessUnit)) {
        // Fail closed for this coded video sequence if an existing SEI
        // cannot be parsed safely; otherwise a later fallback could duplicate it.
        s_HevcHdrSeiInspectionFailed = true;
        return result;
      }
    } else if (nalUnitType <= 31 &&
               firstVclStartCodeOffset == std::numeric_limits<size_t>::max()) {
      firstVclStartCodeOffset = startCodeOffset;
    }

    if (!hasNextNal) {
      break;
    }
    searchFrom = nextStartCodeOffset;
  }

  result.inspected = true;
  result.mdcvAvailable = s_HevcMdcvAvailable || foundMdcvInAccessUnit;
  result.cllAvailable = s_HevcCllAvailable || foundCllInAccessUnit;
  s_HevcMdcvAvailable = result.mdcvAvailable;
  s_HevcCllAvailable = result.cllAvailable;

  // Match Moonlight Qt's policy: supplement only absent metadata. An HEVC
  // MDCV SEI combines primaries and luminance, so both must be available.
  const bool metadataHasPrimaries = metadata.displayPrimaries[0].x != 0;
  const bool metadataHasMasteringLuminance = metadata.maxDisplayLuminance != 0;
  const bool canAddMdcv = metadataHasPrimaries && metadataHasMasteringLuminance;
  const bool canAddCll =
    metadata.maxContentLightLevel != 0 ||
    metadata.maxFrameAverageLightLevel != 0;

  const bool addMdcv = !s_HevcMdcvAvailable && canAddMdcv;
  const bool addCll = !s_HevcCllAvailable && canAddCll;

  if ((!addMdcv && !addCll) ||
      firstVclStartCodeOffset == std::numeric_limits<size_t>::max()) {
    return result;
  }

  const std::vector<unsigned char> seiNal =
    BuildHevcHdrSeiNal(metadata, addMdcv, addCll);

  data.insert(
    data.begin() + firstVclStartCodeOffset,
    seiNal.begin(),
    seiNal.end());
  dataLength += seiNal.size();

  if (addMdcv) {
    s_HevcMdcvAvailable = true;
    result.mdcvAvailable = true;
    result.insertedMdcv = true;
  }
  if (addCll) {
    s_HevcCllAvailable = true;
    result.cllAvailable = true;
    result.insertedCll = true;
  }

  return result;
}


static TimeStamp s_frameDuration;
static TimeStamp s_pktPts;

static TimeStamp s_ptsDiff;
static TimeStamp s_lastSec;

static std::chrono::time_point<std::chrono::steady_clock> s_firstAppend;
static std::chrono::time_point<std::chrono::steady_clock> s_lastTime;

static bool s_hasFirstFrame = false;
static bool s_FramePacingEnabled = false;

static uint32_t total_bytes = 0;
static int m_LastFrameNumber = 0;
static std::atomic<bool> s_PerformanceStatsCollecting{false};

// Fixed-size writable buffer used by FormatVideoStats().
static std::string s_StatString(2048, '\0');

static bool CalculateCaptureTimingLatencyUs(uint64_t hostTimestampUs,
                                            uint64_t clientTimestampUs,
                                            int64_t hostMinusClientOffsetUs,
                                            uint64_t* latencyUs) {
  if (latencyUs == nullptr || hostTimestampUs == 0) {
    return false;
  }

  uint64_t hostTimestampOnClientClockUs;
  if (hostMinusClientOffsetUs >= 0) {
    const uint64_t offsetUs = static_cast<uint64_t>(hostMinusClientOffsetUs);
    if (hostTimestampUs < offsetUs) {
      return false;
    }
    hostTimestampOnClientClockUs = hostTimestampUs - offsetUs;
  } else {
    // Avoid negating INT64_MIN directly.
    const uint64_t offsetMagnitudeUs =
      static_cast<uint64_t>(-(hostMinusClientOffsetUs + 1)) + 1;
    if (hostTimestampUs > std::numeric_limits<uint64_t>::max() - offsetMagnitudeUs) {
      return false;
    }
    hostTimestampOnClientClockUs = hostTimestampUs + offsetMagnitudeUs;
  }

  if (clientTimestampUs < hostTimestampOnClientClockUs) {
    return false;
  }

  *latencyUs = clientTimestampUs - hostTimestampOnClientClockUs;
  return true;
}

static VIDEO_STATS m_ActiveWndVideoStats;
static VIDEO_STATS m_LastWndVideoStats;
static RTP_AUDIO_FEC_STATS s_AudioFecWindowStats = {};
static RTP_AUDIO_FEC_STATS s_LastAudioFecStats = {};
static bool s_AudioFecStatsBaselineValid = false;

static uint32_t AudioFecCounterDelta(uint32_t current, uint32_t previous) {
  // A counter decrease means that the audio queue was reset during the session.
  return current >= previous ? current - previous : current;
}

static void UpdateAudioFecWindowStats(void) {
  s_AudioFecWindowStats = {};
  if (g_Instance == nullptr || !g_Instance->IsAudioBackendEnabled()) {
    s_LastAudioFecStats = {};
    s_AudioFecStatsBaselineValid = false;
    return;
  }

  RTP_AUDIO_FEC_STATS currentStats = {};
  LiGetRTPAudioFecStats(&currentStats);
  if (!s_AudioFecStatsBaselineValid) {
    s_LastAudioFecStats = currentStats;
    s_AudioFecStatsBaselineValid = true;
    return;
  }
  s_AudioFecWindowStats.recoveredPackets = AudioFecCounterDelta(currentStats.recoveredPackets, s_LastAudioFecStats.recoveredPackets);
  s_AudioFecWindowStats.failedBlocks = AudioFecCounterDelta(currentStats.failedBlocks, s_LastAudioFecStats.failedBlocks);
  s_AudioFecWindowStats.outOfOrderPackets = AudioFecCounterDelta(currentStats.outOfOrderPackets, s_LastAudioFecStats.outOfOrderPackets);
  s_LastAudioFecStats = currentStats;
}

MoonlightInstance::SourceListener::SourceListener(
  MoonlightInstance* instance
) : m_Instance(instance) {}

void MoonlightInstance::SourceListener::OnSourceOpen() {
  ClLogMessage("EMSS::OnOpen\n");
  std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
  m_Instance->m_EmssReadyState = EmssReadyState::kOpen;
  m_Instance->m_EmssStateChanged.notify_all();
}

void MoonlightInstance::SourceListener::OnSourceOpenPending() {
  ClLogMessage("EMSS::OnOpenPending\n");
  std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
  m_Instance->m_EmssReadyState = EmssReadyState::kOpenPending;
  m_Instance->m_EmssStateChanged.notify_all();
}

void MoonlightInstance::SourceListener::OnSourceClosed() {
  ClLogMessage("EMSS::OnClosed\n");
  std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
  m_Instance->m_EmssReadyState = EmssReadyState::kClosed;
  m_Instance->m_SourceClosed.store(true, std::memory_order_release);
  m_Instance->m_SourceClosedCV.notify_all();
  m_Instance->m_EmssStateChanged.notify_all();
}

MoonlightInstance::AudioTrackListener::AudioTrackListener(
  MoonlightInstance* instance
) : m_Instance(instance) {}

void MoonlightInstance::AudioTrackListener::OnTrackOpen() {
  ClLogMessage("AUDIO ElementaryMediaTrack::OnTrackOpen\n");
  const auto activeMode = m_Instance->m_AudioTrack.GetActiveDecodingMode();
  const int activeDecodingMode = !activeMode ? 0 :
    (*activeMode == samsung::wasm::ElementaryMediaTrack::ActiveDecodingMode::kHardware ? 1 : 2);
  m_Instance->m_AudioTrackDecodingMode.store(activeDecodingMode);
  const bool emssHardwareActive = activeDecodingMode == 1;
  if (m_Instance->m_OpusToDolbyTranscode.load()) {
    // FFmpeg has already transformed the host Opus stream into Dolby.
    // The path is software-processed regardless of EMSS's output decoder mode.
    m_Instance->m_DolbyHardwareActive.store(false);
    ClLogMessage("Opus-to-Dolby fallback: %s output track opened; active decoder mode=%s\n",
      kOpusDolbyTranscodeEac3 ? "E-AC-3" : "AC-3",
      emssHardwareActive ? "Hardware" : "Software/unknown");
  } else if (m_Instance->m_OpusPassthrough.load()) {
    m_Instance->m_OpusHardwareActive.store(emssHardwareActive);
    ClLogMessage("Opus passthrough: track opened; active decoder mode=%s\n",
      emssHardwareActive ? "Hardware" : "Software/unknown");
  } else if (LiIsAc3AudioNegotiated() || LiIsEac3AudioNegotiated()) {
    const bool hardwareActive = !m_Instance->m_DolbySoftwareDecode.load() && emssHardwareActive;
    m_Instance->m_DolbyHardwareActive.store(hardwareActive);
    const char* decoderMode = m_Instance->m_DolbySoftwareDecode.load()
      ? "Software (FFmpeg)"
      : (hardwareActive ? "Hardware" : "Software/unknown");
    ClLogMessage("Dolby audio: track opened; active decoder mode=%s\n", decoderMode);
  } else {
    m_Instance->m_OpusHardwareActive.store(false);
    m_Instance->m_DolbyHardwareActive.store(false);
  }
  std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
  m_Instance->m_AudioStarted = true;
  m_Instance->m_EmssAudioStateChanged.notify_all();
}

void MoonlightInstance::AudioTrackListener::OnTrackClosed(samsung::wasm::ElementaryMediaTrack::CloseReason) {
  ClLogMessage("AUDIO ElementaryMediaTrack::OnTrackClosed\n");
  std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
  m_Instance->m_AudioStarted = false;
  m_Instance->m_OpusHardwareActive.store(false);
  m_Instance->m_DolbyHardwareActive.store(false);
  m_Instance->m_DolbySoftwareDecode.store(false);
  m_Instance->m_AudioTrackCodec.store(kAudioTrackCodecUnknown);
  m_Instance->m_AudioTrackChannels.store(0);
  m_Instance->m_AudioTrackDecodingMode.store(0);
}

void MoonlightInstance::AudioTrackListener::OnSessionIdChanged(samsung::wasm::SessionId new_session_id) {
  ClLogMessage("AUDIO ElementaryMediaTrack::OnSessionIdChanged\n");
  std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
  m_Instance->m_AudioSessionId.store(new_session_id);
}

MoonlightInstance::VideoTrackListener::VideoTrackListener(
  MoonlightInstance* instance
) : m_Instance(instance) {}

void MoonlightInstance::VideoTrackListener::OnTrackOpen() {
  ClLogMessage("VIDEO ElementaryMediaTrack::OnTrackOpen\n");
  {
    std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
    m_Instance->m_VideoStarted = true;
    m_Instance->m_EmssVideoStateChanged.notify_all();
  }

  m_Instance->StartVideoTextureIfReady();
  LiRequestIdrFrame();
}

void MoonlightInstance::VideoTrackListener::OnTrackClosed(EmssTrackCloseReason reason) {
  const char* reasonName = "unknown";
  switch (reason) {
    case EmssTrackCloseReason::kSourceClosed: reasonName = "source-closed"; break;
    case EmssTrackCloseReason::kSourceError: reasonName = "source-error"; break;
    case EmssTrackCloseReason::kSourceDetached: reasonName = "source-detached"; break;
    case EmssTrackCloseReason::kSourceSuspended: reasonName = "source-suspended"; break;
    case EmssTrackCloseReason::kTrackDisabled: reasonName = "track-disabled"; break;
    case EmssTrackCloseReason::kTrackEnded: reasonName = "track-ended"; break;
    case EmssTrackCloseReason::kTrackSeeking: reasonName = "track-seeking"; break;
    case EmssTrackCloseReason::kUnknown: reasonName = "unknown"; break;
  }
  ClLogMessage("VIDEO ElementaryMediaTrack::OnTrackClosed (reason=%s, value=%d)\n",
    reasonName, static_cast<int>(reason));
  {
    std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
    m_Instance->m_VideoStarted = false;
  }
  m_Instance->m_VideoTextureStartRequested.store(false, std::memory_order_release);
  if (m_Instance->m_VideoTextureRenderer) {
    m_Instance->m_VideoTextureRenderer->Stop();
  }
  if (reason == EmssTrackCloseReason::kSourceError) {
    PostToJs("VideoTrackCloseErrorMsg: The media source closed because of an error.");
  }
}

MoonlightInstance::MediaElementListener::MediaElementListener(
  MoonlightInstance* instance
) : m_Instance(instance) {}

void MoonlightInstance::MediaElementListener::OnCanPlay() {
  ClLogMessage("HTMLMediaElement::OnCanPlay\n");
  m_Instance->m_MediaCanPlay.store(true, std::memory_order_release);
  m_Instance->StartVideoTextureIfReady();
}

void MoonlightInstance::MediaElementListener::OnError(
  samsung::html::MediaError errorCode, const char* errorMessage
) {
  const int numericErrorCode = static_cast<int>(errorCode);
  const std::string detail = errorMessage ? errorMessage : "";
  // Detaching the already-closed EMSS source clears the persistent media element.
  // Tizen reports that empty-source transition as a format error; it is not a
  // playback failure and must not be forwarded as one after the source is detached.
  if (numericErrorCode == 4 && !m_Instance->m_SourceAttached.load()) {
    ClLogMessage("HTMLMediaElement::OnError ignored after EMSS source detach (code=%d): %s\n",
      numericErrorCode, detail.c_str());
    return;
  }
  ClLogMessage("HTMLMediaElement::OnError (code=%d): %s\n",
    numericErrorCode, detail.c_str());
  // Samsung owns errorMessage and its lifetime ends when this callback returns.
  // Copy it into the JS message immediately; the UI will display it only after teardown.
  PostToJs("MediaPipelineErrorMsg: " + std::to_string(numericErrorCode) + "|" + detail);
}

void MoonlightInstance::VideoTrackListener::OnSessionIdChanged(samsung::wasm::SessionId new_session_id) {
  ClLogMessage("VIDEO ElementaryMediaTrack::OnSessionIdChanged\n");
  std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
  m_Instance->m_VideoSessionId.store(new_session_id);
}

void MoonlightInstance::DidChangeFocus(bool got_focus) {
  // Request an IDR frame to dump the frame queue that may have
  // built up from the GL pipeline being stalled.
  if (got_focus) {
    LiRequestIdrFrame();
  }
}

void MoonlightInstance::StartVideoTextureIfReady() {
  if (!m_UseVideoTexture || !m_VideoTextureRenderer ||
      !m_VideoStarted.load(std::memory_order_acquire) ||
      !m_MediaCanPlay.load(std::memory_order_acquire)) {
    return;
  }

  bool expected = false;
  if (!m_VideoTextureStartRequested.compare_exchange_strong(
        expected, true, std::memory_order_acq_rel)) {
    return;
  }

  m_VideoTextureRenderer->Start(&m_VideoTrack, &m_MediaElement);
}

bool MoonlightInstance::InitializeRenderingSurface(int width, int height) {
  if (!m_UseVideoTexture) {
    return true;
  }

  if (!m_VideoTextureRenderer) {
    m_VideoTextureRenderer = std::make_unique<VideoTextureRenderer>();
  }

  if (m_VideoTextureRenderer->InitializeSurface(width, height)) {
    ClLogMessage("VideoTexture rendering surface initialized; selecting WebGL rendering\n");
    PostToJs("VideoTexture renderer: WebGL");
    return true;
  }

  // A graphics-context or external-texture failure must not prevent streaming.
  // Keep the existing HTMLMediaElement path as the per-session fallback.
  m_VideoTextureRenderer.reset();
  m_UseVideoTexture = false;
  ClLogMessage("VideoTexture initialization failed; falling back to MediaElement rendering\n");
  PostToJs("VideoTexture unavailable; falling back to MediaElement");
  return false;
}

int MoonlightInstance::StartupVidDecSetup(int videoFormat, int width, int height, int redrawRate, void* context, int drFlags) {
  // Clear the previous session's level before selecting the codec for this stream.
  s_H264LevelName.clear();
  // Bind the media source to the media element
  g_Instance->m_MediaElement.SetSrc(g_Instance->m_Source.get());
  g_Instance->m_SourceAttached = true;
  ClLogMessage("Waiting to close\n");

  if (!g_Instance->WaitFor(&g_Instance->m_EmssStateChanged, [] {
    return g_Instance->m_EmssReadyState == EmssReadyState::kClosed;
  }, kMediaSetupTimeout)) {
    return MediaSetupWaitFailed("initial close");
  }
  ClLogMessage("Closed\n");

  // Resolve legacy WMP labels to the equivalent EMSS route. The selector's
  // Direct / Process in Moonlight choices are shared by both streaming engines,
  // while EMSS needs the codec-specific route identifier.
  // The callback AddTrack overload is available from ElementaryMediaStreamSource
    // API level 3. Detect that API level directly; has_decoding_mode is a separate
    // capability flag and must not be used as a proxy for API version.
    const auto availableApis = samsung::wasm::GetAvailableApis();
    const auto emssApi = std::find_if(
      availableApis.begin(), availableApis.end(),
      [](const samsung::wasm::TizenTVApiInfo& api) {
        return api.name == "ElementaryMediaStreamSource";
      }
    );
    const bool supportsAsyncAddTrack =
      emssApi != availableApis.end() &&
      std::find(emssApi->api_levels.begin(), emssApi->api_levels.end(), 3u) != emssApi->api_levels.end();

    if (emssApi != availableApis.end()) {
      ClLogMessage("ElementaryMediaStreamSource API version %s; asynchronous AddTrack %s\n",
        emssApi->version.c_str(), supportsAsyncAddTrack ? "available" : "unavailable");
    } else {
      ClLogMessage("ElementaryMediaStreamSource API version unavailable; using synchronous AddTrack\n");
    }

  if (g_Instance->m_AudioBackend == AudioBackend::Emss) {
    if (g_Instance->m_AudioPlaybackMode == "WMP_DIRECT") {
      g_Instance->m_AudioPlaybackMode = g_Instance->m_OpticalOutputEnabled
        ? "EMSS_DOLBY_HARDWARE" : "EMSS_OPUS_HARDWARE";
    } else if (g_Instance->m_AudioPlaybackMode == "WMP_MOONLIGHT_PCM") {
      g_Instance->m_AudioPlaybackMode = g_Instance->m_OpticalOutputEnabled
        ? "EMSS_DOLBY_SOFTWARE" : "EMSS_OPUS_SOFTWARE";
    }
    ClLogMessage("Resolved EMSS audio playback route: %s (Dolby requested=%s)\n",
      g_Instance->m_AudioPlaybackMode.c_str(),
      g_Instance->m_OpticalOutputEnabled ? "yes" : "no");

    const auto emssVersion = samsung::wasm::EmssVersionInfo::Create();
    const bool useHardwareFallback =
      g_Instance->m_AudioPlaybackMode == "EMSS_OPUS_HARDWARE_FALLBACK" ||
      g_Instance->m_AudioPlaybackMode == "EMSS_DOLBY_HARDWARE_FALLBACK";
    const bool useSoftwareDecoding =
      g_Instance->m_AudioPlaybackMode == "EMSS_OPUS_TV" ||
      g_Instance->m_AudioPlaybackMode == "EMSS_DOLBY_TV";
    if ((useHardwareFallback || useSoftwareDecoding) && !emssVersion.has_decoding_mode) {
      ClLogMessage("Selected EMSS audio processing mode is unavailable on this EMSS version\n");
      return -1;
    }
    const auto compressedDecodingMode = useHardwareFallback
      ? samsung::wasm::DecodingMode::kHardwareWithFallback
      : (useSoftwareDecoding ? samsung::wasm::DecodingMode::kSoftware
                             : samsung::wasm::DecodingMode::kHardware);
    const char* compressedDecodingModeName = useHardwareFallback
      ? "HardwareWithFallback" : (useSoftwareDecoding ? "Software" : "Hardware");
    const auto pcmDecodingMode = samsung::wasm::DecodingMode::kHardware;
    auto registeredChannelCount = [](samsung::wasm::ChannelLayout layout) {
      switch (layout) {
        case samsung::wasm::ChannelLayout::kStereo: return 2;
        case samsung::wasm::ChannelLayout::k5_1:
        case samsung::wasm::ChannelLayout::k5_1Back: return 6;
        case samsung::wasm::ChannelLayout::k7_1: return 8;
        default: return 0;
      }
    };
    auto registeredAudioCodec = [](samsung::wasm::SampleFormat format) {
      switch (format) {
        case samsung::wasm::SampleFormat::kS16: return kAudioTrackCodecPcm;
        case samsung::wasm::SampleFormat::kPlanarF32: return kAudioTrackCodecOpus;
        case samsung::wasm::SampleFormat::kAc3: return kAudioTrackCodecAc3;
        case samsung::wasm::SampleFormat::kEac3: return kAudioTrackCodecEac3;
        default: return kAudioTrackCodecUnknown;
      }
    };

    auto reportAudioTrackFailure = [&](const char* description, const char* emssModeName,
                                       const char* streamCodecName, const char* selectedModeName,
                                       int operationResult) {
      {
        std::lock_guard<std::mutex> lock(g_Instance->m_Mutex);
        g_Instance->m_AudioTrackAddResult = operationResult;
      }
      if (operationResult == static_cast<int>(EmssOperationResult::kNotSupported)) {
        PostToJs(std::string("AudioTrackNotSupportedMsg: ") + description + "|" +
          emssModeName + "|" + streamCodecName + "|" + selectedModeName + "|" +
          std::to_string(operationResult));
        return ERROR_AUDIO_TRACK_NOT_SUPPORTED;
      }
      PostToJs(std::string("AudioTrackAddFailedMsg: ") + description + "|" +
        emssModeName + "|" + streamCodecName + "|" + selectedModeName + "|" +
        std::to_string(operationResult));
      return ERROR_AUDIO_TRACK_ADD_FAILED;
    };

    auto addAudioTrack = [&](const auto& trackConfig, const char* description, const char* emssModeName,
                             const char* streamCodecName, const char* selectedModeName) -> int {
      if (supportsAsyncAddTrack) {
        {
          std::lock_guard<std::mutex> lock(g_Instance->m_Mutex);
          g_Instance->m_AudioTrackAddCompleted = false;
          g_Instance->m_AudioTrackAddResult = -1;
        }

        auto request = g_Instance->m_Source->AddTrack(
          trackConfig,
          [instance = g_Instance](
            EmssOperationResult result,
            samsung::wasm::ElementaryMediaTrack track
          ) {
            {
              std::lock_guard<std::mutex> lock(instance->m_Mutex);
              instance->m_AudioTrackAddResult = static_cast<int>(result);
              if (result == EmssOperationResult::kSuccess) {
                instance->m_AudioTrack = std::move(track);
                instance->m_AudioTrack.SetListener(&instance->m_AudioTrackListener);
              }
              instance->m_AudioTrackAddCompleted = true;
            }
            instance->m_EmssAudioTrackAdded.notify_all();
          }
        );

        if (!request) {
          const int operationResult = static_cast<int>(request.operation_result);
          ClLogMessage(
            "EMSS rejected the asynchronous %s registration request (OperationResult=%d)\n",
            description, operationResult);
          return reportAudioTrackFailure(description, emssModeName, streamCodecName, selectedModeName, operationResult);
        }

        if (!g_Instance->WaitFor(&g_Instance->m_EmssAudioTrackAdded, [] {
          return g_Instance->m_AudioTrackAddCompleted;
        }, kMediaSetupTimeout)) {
          return MediaSetupWaitFailed("audio track registration");
        }

        int operationResult;
        {
          std::lock_guard<std::mutex> lock(g_Instance->m_Mutex);
          operationResult = g_Instance->m_AudioTrackAddResult;
        }
        if (operationResult != static_cast<int>(EmssOperationResult::kSuccess)) {
          ClLogMessage(
            "EMSS rejected the asynchronous %s registration (OperationResult=%d)\n",
            description, operationResult);
          return reportAudioTrackFailure(description, emssModeName, streamCodecName, selectedModeName, operationResult);
        }
      } else {
        auto result = g_Instance->m_Source->AddTrack(trackConfig);
        if (!result) {
          const int operationResult = static_cast<int>(result.operation_result);
          ClLogMessage(
            "Synchronous %s track creation failed (OperationResult=%d)\n",
            description, operationResult);
          PostToJs(std::string("AudioTrackAddFailedMsg: ") + description + "|" +
            emssModeName + "|" + streamCodecName + "|" + selectedModeName + "|" +
            std::to_string(operationResult));
          return ERROR_AUDIO_TRACK_ADD_FAILED;
        }
        g_Instance->m_AudioTrack = std::move(*result);
        g_Instance->m_AudioTrack.SetListener(&g_Instance->m_AudioTrackListener);
      }
      return 0;
    };

    auto addPcmTrack = [&](const samsung::wasm::ChannelLayout& channelLayout,
                           const char* streamCodecName, const char* selectedModeName) {
      const auto sampleFormat = samsung::wasm::SampleFormat::kS16;
      const int result = addAudioTrack(
        samsung::wasm::ElementaryAudioTrackConfig {
          "audio/webm; codecs=\"pcm\"",
          {},
          pcmDecodingMode,
          sampleFormat,
          channelLayout,
          kSampleRate,
        },
        "PCM audio track", "Hardware", streamCodecName, selectedModeName);
      if (result != 0) {
        ClLogMessage("PCM audio track setup failed (error=%d)\n", result);
        return result;
      }
      g_Instance->m_AudioTrackCodec.store(registeredAudioCodec(sampleFormat));
      g_Instance->m_AudioTrackChannels.store(registeredChannelCount(channelLayout));
      return 0;
    };

    g_Instance->m_AudioTrackCodec.store(kAudioTrackCodecUnknown);
    g_Instance->m_AudioTrackChannels.store(0);
    g_Instance->m_AudioTrackDecodingMode.store(0);
    if (LiIsAc3AudioNegotiated() || LiIsEac3AudioNegotiated()) {
      const bool isEac3 = LiIsEac3AudioNegotiated();
      const char* codecName = isEac3 ? "E-AC-3" : "AC-3";
      auto effectiveAudioConfig = g_Instance->m_AudioConfig;
      auto channelCount = CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(effectiveAudioConfig);

      if (!isEac3 && channelCount == 8) {
        effectiveAudioConfig = AUDIO_CONFIGURATION_51_SURROUND;
        g_Instance->m_AudioConfig = effectiveAudioConfig;
        channelCount = 6;
        ClLogMessage("AC-3 negotiated with 7.1 selected; falling back to 5.1 for this stream\n");
      }

      samsung::wasm::ChannelLayout channelLayout;
      switch (channelCount) {
        case 2:
          channelLayout = samsung::wasm::ChannelLayout::kStereo;
          break;
        case 6:
          channelLayout = g_Instance->m_DolbyChannelLayout == "Normal"
            ? samsung::wasm::ChannelLayout::k5_1
            : samsung::wasm::ChannelLayout::k5_1Back;
          break;
        case 8:
          channelLayout = samsung::wasm::ChannelLayout::k7_1;
          break;
        default:
          ClLogMessage("Unsupported channel layout for negotiated Dolby audio: %d\n", channelCount);
          return -1;
      }

      if (g_Instance->m_AudioPlaybackMode == "EMSS_DOLBY_SOFTWARE") {
        ClLogMessage("Using FFmpeg Dolby decode to PCM for Moonlight processing\n");
        g_Instance->m_DolbySoftwareDecode.store(true);
        const int addResult = addPcmTrack(channelLayout, codecName, compressedDecodingModeName);
        if (addResult != 0) return addResult;
      } else if (g_Instance->m_AudioPlaybackMode == "EMSS_DOLBY_HARDWARE" ||
                 g_Instance->m_AudioPlaybackMode == "EMSS_DOLBY_HARDWARE_FALLBACK" ||
                 g_Instance->m_AudioPlaybackMode == "EMSS_DOLBY_TV") {
        const char* mimeType = isEac3
          ? "audio/mp4; codecs=\"ec-3\"" : "audio/mp4; codecs=\"ac-3\"";
        const auto sampleFormat = isEac3
          ? samsung::wasm::SampleFormat::kEac3
          : samsung::wasm::SampleFormat::kAc3;
        ClLogMessage("Attempting compressed EMSS %s passthrough (%d channels, decoding=%s)\n",
          codecName, channelCount,
          compressedDecodingModeName);
        const int addResult = addAudioTrack(
          samsung::wasm::ElementaryAudioTrackConfig {
            mimeType,
            {},
            compressedDecodingMode,
            sampleFormat,
            channelLayout,
            kSampleRate,
          },
          codecName, compressedDecodingModeName, codecName, compressedDecodingModeName);
        if (addResult != 0) {
          ClLogMessage("Failed to create the selected %s audio track (error=%d)\n",
            codecName, addResult);
          return addResult;
        }
        g_Instance->m_AudioTrackCodec.store(registeredAudioCodec(sampleFormat));
        g_Instance->m_AudioTrackChannels.store(registeredChannelCount(channelLayout));
        g_Instance->m_DolbySoftwareDecode.store(false);
      } else {
        ClLogMessage("Selected audio playback mode '%s' cannot handle negotiated %s input\n",
          g_Instance->m_AudioPlaybackMode.c_str(), codecName);
        return -1;
      }
    } else {
      g_Instance->m_DolbySoftwareDecode.store(false);
      const int outputChannels = CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(g_Instance->m_AudioConfig);
      samsung::wasm::ChannelLayout channelLayout;
      switch (outputChannels) {
        case 2:
          channelLayout = samsung::wasm::ChannelLayout::kStereo;
          break;
        case 6:
          channelLayout = g_Instance->m_DolbyChannelLayout == "Normal"
            ? samsung::wasm::ChannelLayout::k5_1
            : samsung::wasm::ChannelLayout::k5_1Back;
          break;
        case 8:
          channelLayout = samsung::wasm::ChannelLayout::k7_1;
          break;
        default:
          ClLogMessage("Unsupported channel layout for Opus audio: %d\n", outputChannels);
          return -1;
      }

      // If Dolby is requested but the host fell back to Opus, preserve the
      // selected EMSS decoding mode while adapting the compressed input.
      // Moonlight processing is the exception: libopus produces PCM directly,
      // avoiding an unnecessary Opus -> Dolby -> PCM encode/decode cycle.
      const bool processOpusInMoonlight =
        g_Instance->m_AudioPlaybackMode == "EMSS_OPUS_SOFTWARE" ||
        g_Instance->m_AudioPlaybackMode == "EMSS_DOLBY_SOFTWARE";
      if (g_Instance->m_OpticalOutputEnabled && !processOpusInMoonlight) {
        const char* targetCodecName = kOpusDolbyTranscodeEac3 ? "E-AC-3" : "AC-3";
        {
          const char* targetMimeType = kOpusDolbyTranscodeEac3
            ? "audio/mp4; codecs=\"ec-3\"" : "audio/mp4; codecs=\"ac-3\"";
          const auto targetSampleFormat = kOpusDolbyTranscodeEac3
            ? samsung::wasm::SampleFormat::kEac3
            : samsung::wasm::SampleFormat::kAc3;
          ClLogMessage("Adapting Opus to %s for the selected Dolby playback route (%d channels)\n",
            targetCodecName, outputChannels);
          const int addResult = addAudioTrack(
            samsung::wasm::ElementaryAudioTrackConfig {
              targetMimeType,
              {},
              compressedDecodingMode,
              targetSampleFormat,
              channelLayout,
              kSampleRate,
            },
            targetCodecName, compressedDecodingModeName, "Opus", compressedDecodingModeName);
          if (addResult != 0) {
            ClLogMessage("Failed to create the selected %s transcoding track (error=%d)\n",
              targetCodecName, addResult);
            return addResult;
          }
          g_Instance->m_AudioTrackCodec.store(registeredAudioCodec(targetSampleFormat));
          g_Instance->m_AudioTrackChannels.store(registeredChannelCount(channelLayout));
          g_Instance->m_OpusToDolbyTranscode.store(true);
        }
      } else if (g_Instance->m_AudioPlaybackMode == "EMSS_OPUS_HARDWARE" ||
                 g_Instance->m_AudioPlaybackMode == "EMSS_OPUS_HARDWARE_FALLBACK" ||
                 g_Instance->m_AudioPlaybackMode == "EMSS_OPUS_TV") {
        ClLogMessage("Attempting compressed Opus passthrough (decoding=%s)\n",
          compressedDecodingModeName);
        const auto sampleFormat = samsung::wasm::SampleFormat::kPlanarF32;
        const int addResult = addAudioTrack(
          samsung::wasm::ElementaryAudioTrackConfig {
            "audio/webm; codecs=\"opus\"",
            {},
            compressedDecodingMode,
            sampleFormat,
            channelLayout,
            kSampleRate,
          },
          "Opus audio track", compressedDecodingModeName, "Opus", compressedDecodingModeName);
        if (addResult != 0) {
          ClLogMessage("Failed to create the Samsung-supported Opus audio track (error=%d)\n",
            addResult);
          return addResult;
        }
        g_Instance->m_AudioTrackCodec.store(registeredAudioCodec(sampleFormat));
        g_Instance->m_AudioTrackChannels.store(registeredChannelCount(channelLayout));
        g_Instance->m_OpusPassthrough.store(true);
      } else if (g_Instance->m_AudioPlaybackMode == "EMSS_OPUS_SOFTWARE" ||
                 g_Instance->m_AudioPlaybackMode == "EMSS_DOLBY_SOFTWARE") {
        ClLogMessage("Using the libopus + PCM route for Moonlight processing\n");
        g_Instance->m_OpusPassthrough.store(false);
        g_Instance->m_OpusHardwareActive.store(false);
        const int addResult = addPcmTrack(channelLayout, "Opus", compressedDecodingModeName);
        if (addResult != 0) return addResult;
      } else {
        ClLogMessage("Selected audio playback mode '%s' is incompatible with negotiated Opus input\n",
          g_Instance->m_AudioPlaybackMode.c_str());
        return -1;
      }
    }
  }
  {
    const char *mimetype = "video/mp4"; // MIME-type: Video MP4 Container
    std::string h264MimeType;
    std::string h264LevelName;
    if (videoFormat & VIDEO_FORMAT_H264) {
      const bool automaticLevel = g_Instance->m_H264Level == "Auto";
      const auto* h264Level = automaticLevel
        ? SelectH264Level(width, height, redrawRate)
        : FindH264Level(g_Instance->m_H264Level);
      if (h264Level == nullptr) {
        if (automaticLevel) {
          ClLogMessage("H.264 stream dimensions or frame rate exceed the supported level range (%dx%d at %d FPS)\n",
            width, height, redrawRate);
        } else {
          ClLogMessage("Invalid manual H.264 level selected: %s\n", g_Instance->m_H264Level.c_str());
        }
        return -1;
      }
      h264LevelName = h264Level->name;
      s_H264LevelName = h264LevelName;

      char codecString[64];
      std::snprintf(codecString, sizeof(codecString), "video/mp4; codecs=\"avc1.6400%02X\"",
        h264Level->levelIdc);
      h264MimeType = codecString;
      mimetype = h264MimeType.c_str();
      ClLogMessage("Video codec profile selected: H.264 High Profile Level %s (%s, %dx%d at %d FPS)\n",
        h264Level->name, automaticLevel ? "automatic" : "manual override", width, height, redrawRate);
    } else if (videoFormat & VIDEO_FORMAT_H265) {
      mimetype = "video/mp4; codecs=\"hev1.1.6.L153.B0\""; // Video Codec: HEVC Main Level Profile 5.1
      /* NOTE: Depending on the capabilities of the TV, it may support higher-level codec profiles, such as:
      5.2 (hev1.1.6.L156.B0); */
      ClLogMessage("Video codec profile selected: HEVC Main Level Profile 5.1\n");
    } else if (videoFormat & VIDEO_FORMAT_H265_MAIN10) {
      mimetype = "video/mp4; codecs=\"hev1.2.4.L153.B0\""; // Video Codec: HEVC Main10 Level Profile 5.1
      /* NOTE: Depending on the capabilities of the TV, it may support higher-level codec profiles, such as:
      5.2 (hev1.2.4.L156.B0); */
      ClLogMessage("Video codec profile selected: HEVC Main10 Level Profile 5.1\n");
    } else if (videoFormat & VIDEO_FORMAT_AV1_MAIN8) {
      mimetype = "video/mp4; codecs=\"av01.0.13M.08\""; // Video Codec: AV1 Main Level Profile 5.1
      /* NOTE: Depending on the capabilities of the TV, it may support higher-level codec profiles, such as:
      5.2 (av01.0.14M.08); */
      ClLogMessage("Video codec profile selected: AV1 Main Level Profile 5.1\n");
    } else if (videoFormat & VIDEO_FORMAT_AV1_MAIN10) {
      mimetype = "video/mp4; codecs=\"av01.0.13M.10\""; // Video Codec: AV1 Main10 Level Profile 5.1
      /* NOTE: Depending on the capabilities of the TV, it may support higher-level codec profiles, such as:
      5.2 (av01.0.14M.10); */
      ClLogMessage("Video codec profile selected: AV1 Main10 Level Profile 5.1\n");
    } else {
      ClLogMessage("Failed to select video codec profile (videoFormat=0x%x)\n", videoFormat);
      return -1;
    }

    ClLogMessage("Using mimeType %s\n", mimetype);
    const char* videoCodecName =
      (videoFormat & VIDEO_FORMAT_H264) ? "H.264" :
      (videoFormat & (VIDEO_FORMAT_H265 | VIDEO_FORMAT_H265_MAIN10)) ? "HEVC" :
      (videoFormat & (VIDEO_FORMAT_AV1_MAIN8 | VIDEO_FORMAT_AV1_MAIN10)) ? "AV1" : "unknown";

    auto reportVideoTrackAddFailure = [&](EmssOperationResult result) -> int {
      const int operationResult = static_cast<int>(result);
      if (result == EmssOperationResult::kNotSupported) {
        PostToJs(std::string("VideoTrackNotSupportedMsg: ") + videoCodecName + "|" +
          mimetype + "|" + std::to_string(width) + "|" + std::to_string(height) + "|" +
          std::to_string(redrawRate) + "|" + std::to_string(operationResult));
        return ERROR_VIDEO_TRACK_NOT_SUPPORTED;
      }

      const char* invalidConfigResult = nullptr;
      switch (result) {
        case EmssOperationResult::kConfigInvalidCodec:
        case EmssOperationResult::kConfigInvalidFramerate:
        case EmssOperationResult::kConfigInvalidResolution:
        case EmssOperationResult::kConfigInvalidMimeType:
        case EmssOperationResult::kConfigInvalid:
          invalidConfigResult = result == EmssOperationResult::kConfigInvalidCodec ? "kConfigInvalidCodec" :
            result == EmssOperationResult::kConfigInvalidFramerate ? "kConfigInvalidFramerate" :
            result == EmssOperationResult::kConfigInvalidResolution ? "kConfigInvalidResolution" :
            result == EmssOperationResult::kConfigInvalidMimeType ? "kConfigInvalidMimeType" :
            "kConfigInvalid";
          break;
        default:
          break;
      }
      if (invalidConfigResult) {
        PostToJs(std::string("VideoTrackConfigInvalidMsg: ") + invalidConfigResult + "|" +
          videoCodecName + "|" + mimetype + "|" + std::to_string(width) + "|" +
          std::to_string(height) + "|" + std::to_string(redrawRate) + "|" +
          std::to_string(operationResult));
      } else {
        PostToJs(std::string("VideoTrackAddFailedMsg: ") + videoCodecName + "|" +
          mimetype + "|" + std::to_string(width) + "|" + std::to_string(height) + "|" +
          std::to_string(redrawRate) + "|" + std::to_string(operationResult));
      }
      return ERROR_VIDEO_TRACK_ADD_FAILED;
    };
    const samsung::wasm::ElementaryVideoTrackConfig videoTrackConfig {
      mimetype, // MIME-type: Selected Video Format
      {}, // Extradata: Empty
      samsung::wasm::DecodingMode::kHardware, // Decoding mode: Hardware
      static_cast<uint32_t>(width), // Video resolution: Width
      static_cast<uint32_t>(height), // Video resolution: Height
      static_cast<uint32_t>(redrawRate), // Framerate: Numerator
      1, // Framerate: Denominator
    };



    if (supportsAsyncAddTrack) {
      {
        std::lock_guard<std::mutex> lock(g_Instance->m_Mutex);
        g_Instance->m_VideoTrackAddCompleted = false;
        g_Instance->m_VideoTrackAddResult = -1;
      }

      auto add_track_request = g_Instance->m_Source->AddTrack(
        videoTrackConfig,
        [instance = g_Instance](
          EmssOperationResult result,
          samsung::wasm::ElementaryMediaTrack track
        ) {
          {
            std::lock_guard<std::mutex> lock(instance->m_Mutex);
            instance->m_VideoTrackAddResult = static_cast<int>(result);
            if (result == EmssOperationResult::kSuccess) {
              instance->m_VideoTrack = std::move(track);
              instance->m_VideoTrack.SetListener(&instance->m_VideoTrackListener);
            }
            instance->m_VideoTrackAddCompleted = true;
          }
          instance->m_EmssVideoTrackAdded.notify_all();
        }
      );

      if (!add_track_request) {
        const int operationResult = static_cast<int>(add_track_request.operation_result);
        ClLogMessage(
          "EMSS rejected the asynchronous video track registration request "
          "(OperationResult=%d; %s, %dx%d at %d FPS)\n",
          operationResult, mimetype, width, height, redrawRate);
        return reportVideoTrackAddFailure(add_track_request.operation_result);
      }

      if (!g_Instance->WaitFor(&g_Instance->m_EmssVideoTrackAdded, [] {
        return g_Instance->m_VideoTrackAddCompleted;
      }, kMediaSetupTimeout)) {
        return MediaSetupWaitFailed("video track registration");
      }

      int operationResult;
      {
        std::lock_guard<std::mutex> lock(g_Instance->m_Mutex);
        operationResult = g_Instance->m_VideoTrackAddResult;
      }
      if (operationResult != static_cast<int>(EmssOperationResult::kSuccess)) {
        ClLogMessage(
          "EMSS rejected the asynchronous video track (OperationResult=%d; %s, %dx%d at %d FPS)\n",
          operationResult, mimetype, width, height, redrawRate);
        return reportVideoTrackAddFailure(static_cast<EmssOperationResult>(operationResult));
      }
    } else {
      ClLogMessage(
        "WASM Player API level below 3; using synchronous video track registration "
        "(failure reason cannot be identified; reporting generic track-creation failure)\n");
      auto add_track_result = g_Instance->m_Source->AddTrack(videoTrackConfig);
      if (add_track_result) {
        g_Instance->m_VideoTrack = std::move(*add_track_result);
        g_Instance->m_VideoTrack.SetListener(&g_Instance->m_VideoTrackListener);
      } else {
        ClLogMessage(
          "Synchronous video track creation failed (OperationResult=%d; %s, %dx%d at %d FPS)\n",
          static_cast<int>(add_track_result.operation_result),
          mimetype, width, height, redrawRate);
        PostToJs(std::string("VideoTrackAddFailedMsg: ") + videoCodecName + "|" +
          mimetype + "|" + std::to_string(width) + "|" + std::to_string(height) + "|" +
          std::to_string(redrawRate) + "|" +
          std::to_string(static_cast<int>(add_track_result.operation_result)));
        return ERROR_VIDEO_TRACK_ADD_FAILED;
      }
    }
  }

  ClLogMessage("Inb4 source open\n");
  g_Instance->m_Source->Open([](EmssOperationResult){});
  if (!g_Instance->WaitFor(&g_Instance->m_EmssStateChanged, [] {
    return g_Instance->m_EmssReadyState == EmssReadyState::kOpenPending ||
           g_Instance->m_EmssReadyState == EmssReadyState::kOpen;
  }, kMediaSetupTimeout)) {
    return MediaSetupWaitFailed("open");
  }

  ClLogMessage("Source ready to open\n");
  g_Instance->m_MediaElement.Play([](EmssOperationResult err) {
    if (err != EmssOperationResult::kSuccess) {
      ClLogMessage("Play error\n");
    } else {
      ClLogMessage("Play success\n");
    }
  });

  ClLogMessage("Waiting to start\n");
  // Only the EMSS backend opens an audio track, so the Web Audio backend has nothing to wait for
  if (g_Instance->m_AudioBackend == AudioBackend::Emss) {
    if (!g_Instance->WaitFor(&g_Instance->m_EmssAudioStateChanged, [] {
      return g_Instance->m_AudioStarted.load();
    }, kMediaSetupTimeout)) {
      return MediaSetupWaitFailed("audio start");
    }
  }
  if (!g_Instance->WaitFor(&g_Instance->m_EmssVideoStateChanged, [] {
    return g_Instance->m_VideoStarted.load();
  }, kMediaSetupTimeout)) {
    return MediaSetupWaitFailed("video start");
  }

  ClLogMessage("Started\n");
  return 0;
}

int MoonlightInstance::VidDecSetup(int videoFormat, int width, int height, int redrawRate, void* context, int drFlags) {
  ClLogMessage("Video decoding setup has started.\n");

  // Resize the decode buffer based on initial decode buffer length
  s_DecodeBuffer.resize(INITIAL_DECODE_BUFFER_LEN);

  // Set the video format, video resolution and video frame rate based on the input parameters
  s_VideoFormat = videoFormat;
  s_Width = width;
  s_Height = height;
  s_Framerate = redrawRate;

  // Calculate frame duration from the frame rate
  s_frameDuration = TimeStamp(1.0 / (float)redrawRate);

  // Initialize packet timestamp to zero
  s_pktPts = 0s;

  // Flag indicating whether this is the first frame of video to be decoded
  s_hasFirstFrame = false;

  // Reset HDR SEI tracking for the new stream.
  s_HevcMdcvAvailable = false;
  s_HevcCllAvailable = false;
  s_HevcHdrSeiInspectionFailed = false;
  s_HdrMetadataFallbackStatusLogged = false;
  s_HdrMetadataFallbackInspectionWarningLogged = false;

  // Initialize the last second timestamp to zero
  s_lastSec = 0s;

  // Initialize the timestamp difference to zero
  s_ptsDiff = 0s;

  // Set the frame pacing flag based on instance configuration
  s_FramePacingEnabled = g_Instance->m_FramePacingEnabled;

  // Preallocate space for the performance stats string
  s_StatString.resize(1000);

  // Clear active window video statistics to start fresh
  memset(&m_ActiveWndVideoStats, 0, sizeof(m_ActiveWndVideoStats));

  // Clear last window video statistics from previous session
  memset(&m_LastWndVideoStats, 0, sizeof(m_LastWndVideoStats));

  // Reset last frame number to prevent massive integer underflow on subsequent streams
  m_LastFrameNumber = 0;
  s_PerformanceStatsCollecting = false;

  // Reset received video and audio byte counts for the new stream.
  total_bytes = 0;
  g_Instance->m_AudioBytesReceived.store(0, std::memory_order_relaxed);
  s_AudioFecWindowStats = {};
  s_LastAudioFecStats = {};
  s_AudioFecStatsBaselineValid = false;

  // Ensure that StartupVidDecSetup is called every time when VidDecSetup is invoked to reinitialize the media pipeline
  int initVidDec = StartupVidDecSetup(videoFormat, width, height, redrawRate, context, drFlags);

  // Check and handle errors from video decoding configuration and propagating failures
  if (initVidDec != 0) {
    ClLogMessage("Initialization of video decoding configuration failed: %d\n", initVidDec);
    return initVidDec;
  }

  return DR_OK;
}

void MoonlightInstance::VidDecCleanup(void) {
  // Clear the decode buffer
  s_DecodeBuffer.clear();

  // Shrink the decode buffer to fit its contents
  s_DecodeBuffer.shrink_to_fit();
}

bool MoonlightInstance::TryBeginPerformanceStatsCallback() {
  constexpr uint32_t kEnabled = 0x80000000u;
  constexpr uint32_t kActiveMask = 0x7fffffffu;
  uint32_t state = m_PerformanceStatsCallbackState.load(std::memory_order_acquire);
  while (state & kEnabled) {
    if ((state & kActiveMask) == kActiveMask) return false;
    if (m_PerformanceStatsCallbackState.compare_exchange_weak(
            state, state + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
      return true;
    }
  }
  return false;
}

void MoonlightInstance::EndPerformanceStatsCallback() {
  constexpr uint32_t kActiveMask = 0x7fffffffu;
  const uint32_t previous =
      m_PerformanceStatsCallbackState.fetch_sub(1, std::memory_order_acq_rel);
  if ((previous & kActiveMask) == 1) {
    std::lock_guard<std::mutex> lock(m_PerformanceStatsCallbackDrainMutex);
    m_PerformanceStatsCallbacksDrained.notify_all();
  }
}

void MoonlightInstance::DisableAndDrainPerformanceStatsCallbacks() {
  constexpr uint32_t kEnabled = 0x80000000u;
  constexpr uint32_t kActiveMask = 0x7fffffffu;
  // Clearing the enabled bit and admitting a callback are serialized by the
  // same atomic word. A callback either increments the active count first and
  // is drained here, or observes the disabled bit and does no overlay work.
  m_PerformanceStatsCallbackState.fetch_and(~kEnabled, std::memory_order_acq_rel);
  std::unique_lock<std::mutex> lock(m_PerformanceStatsCallbackDrainMutex);
  m_PerformanceStatsCallbacksDrained.wait(lock, [&]() {
    return (m_PerformanceStatsCallbackState.load(std::memory_order_acquire) &
            kActiveMask) == 0;
  });
}

int MoonlightInstance::VidDecSubmitDecodeUnit(PDECODE_UNIT decodeUnit) {
  // Check if video playback has not started
  if (!g_Instance->m_VideoStarted) {
    return DR_OK;
  }

  // Admission is atomic with the hide transition. If collection has been
  // disabled, this callback performs no overlay-only measurements. If it was
  // already admitted, the hide request waits for this callback to leave.
  const bool collectPerformanceStats = g_Instance->TryBeginPerformanceStatsCallback();
  struct PerformanceStatsCallbackGuard {
    MoonlightInstance* instance;
    bool active;
    ~PerformanceStatsCallbackGuard() {
      if (active) instance->EndPerformanceStatsCallback();
    }
  } performanceStatsCallbackGuard{g_Instance, collectPerformanceStats};

  // Measure only the interval from the host-provided processing timestamp to
  // entry into this renderer callback. This is not decode-completion or display latency.
  bool captureTimingLatencyValid = false;
  uint64_t captureTimingLatencyUs = 0;
  if (collectPerformanceStats &&
      g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed) &&
      decodeUnit->hostCaptureTimeUs != 0) {
    CAPTURE_TIMING_INFO captureTimingInfo = {};
    if (LiGetCaptureTimingInfo(&captureTimingInfo) &&
        captureTimingInfo.supported && captureTimingInfo.synchronized) {
      const uint64_t clientTimestampUs = LiGetMicroseconds();
      captureTimingLatencyValid = CalculateCaptureTimingLatencyUs(
        decodeUnit->hostCaptureTimeUs,
        clientTimestampUs,
        captureTimingInfo.clockOffsetUs,
        &captureTimingLatencyUs);
    }
  }

  if (collectPerformanceStats &&
      g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed) &&
      !s_PerformanceStatsCollecting.load(std::memory_order_relaxed)) {
    // Start with a clean measurement window when statistics are enabled mid-stream.
    memset(&m_ActiveWndVideoStats, 0, sizeof(m_ActiveWndVideoStats));
    memset(&m_LastWndVideoStats, 0, sizeof(m_LastWndVideoStats));
    m_LastFrameNumber = 0;
    total_bytes = 0;
    g_Instance->m_AudioBytesReceived.store(0, std::memory_order_relaxed);
    g_Instance->m_AudioBytesOutput.store(0, std::memory_order_relaxed);
    s_PerformanceStatsCollecting.store(true, std::memory_order_relaxed);
  } else if (!g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
    s_PerformanceStatsCollecting.store(false, std::memory_order_relaxed);
  }

  // Declare variables for entry data, offset, and total length
  PLENTRY entry;
  unsigned int offset;
  unsigned int totalLength;

  // Build one packet from multiple data chunks
  totalLength = decodeUnit->fullLength;

  // Check if the frame type from the decoding unit is IDR frame
  if (decodeUnit->frameType == FRAME_TYPE_IDR) {
    // Add some extra space in case we need to do an SPS fixup
    totalLength += MAX_SPS_EXTRA_SIZE;
  }

  // Ensure the decode buffer is large enough to hold the full packet
  if (totalLength > s_DecodeBuffer.size()) {
    // Resize decode buffer to accommodate the larger data
    s_DecodeBuffer.resize(totalLength);
  }

  // Initialize the entry pointer to the start of the buffer list
  entry = decodeUnit->bufferList;

  // Initialize the offset to 0 before starting to copy data
  offset = 0;

  // Iterate through the buffer list of video data entries
  while (entry != NULL) {
    // Copy the data of the current entry to the decode buffer at the specified offset
    memcpy(&s_DecodeBuffer[offset], entry->data, entry->length);
    // Update the offset based on the length of the copied data
    offset += entry->length;
    // Move to the next entry in the buffer list
    entry = entry->next;
  }

  
  // Supplement HEVC Main10 access units with Sunshine HDR metadata only when
  // the corresponding SEI is not already available in the original bitstream.
  if (s_VideoFormat & VIDEO_FORMAT_H265_MAIN10) {
    SS_HDR_METADATA hdrMetadata = {};
    if (LiGetHdrMetadata(&hdrMetadata)) {
      size_t packetLength = offset;
      const auto fallback = ApplyHevcHdrMetadataFallback(
        s_DecodeBuffer,
        packetLength,
        hdrMetadata,
        decodeUnit->frameType == FRAME_TYPE_IDR);

      if (packetLength > std::numeric_limits<unsigned int>::max()) {
        ClLogMessage("HEVC packet size overflow after HDR metadata insertion\n");
        return DR_NEED_IDR;
      }
      offset = static_cast<unsigned int>(packetLength);

      if (!fallback.inspected && !s_HdrMetadataFallbackInspectionWarningLogged) {
        ClLogMessage(
          "HEVC HDR metadata fallback: unable to inspect the Annex-B access unit; injection skipped.\n");
        s_HdrMetadataFallbackInspectionWarningLogged = true;
      }

      if (fallback.inspected && !s_HdrMetadataFallbackStatusLogged) {
        ClLogMessage(
          "HEVC HDR metadata: MDCV=%s%s, CLL=%s%s\n",
          fallback.mdcvAvailable ? "available" : "missing",
          fallback.insertedMdcv ? " (fallback inserted)" : "",
          fallback.cllAvailable ? "available" : "missing",
          fallback.insertedCll ? " (fallback inserted)" : "");
        s_HdrMetadataFallbackStatusLogged = true;
      }
    }
  }

  // Get the current time
  auto now = std::chrono::steady_clock::now();

  // Check if this is the first video frame
  if (!s_hasFirstFrame) {
    // Record the time of the first frame
    s_firstAppend = std::chrono::steady_clock::now();
    // Update the flag to indicate that the first frame has been processed
    s_hasFirstFrame = true;
  }

  // Measure pacing duration only when it will be used by the statistics overlay.
  uint32_t pacingStart = 0;
  if (collectPerformanceStats && g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
    pacingStart = LiGetMillis();
  }

  // Check if the frame pacing is enabled
  if (s_FramePacingEnabled) {
    // Calculate the time elapsed since the first frame
    TimeStamp fromStart = now - s_firstAppend;
    // Wait until the packet timestamp is within the frame time margin
    while (s_pktPts > fromStart - s_ptsDiff + kFrameTimeMargin) {
      // Calculate the remaining wait time until the packet timestamp is within the frame time margin
      TimeStamp waitTime = s_pktPts - (fromStart - s_ptsDiff + kFrameTimeMargin);
      // Sleep through most of the wait to free up the CPU for the other streaming threads,
      // and only spin for the final stretch in case the sleep wakes up late
      if (waitTime > kPacingSpinTime) {
        usleep(std::chrono::duration_cast<std::chrono::microseconds>(waitTime - kPacingSpinTime).count());
      }
      // Update the current time and recalculate the elapsed time
      now = std::chrono::steady_clock::now();
      fromStart = now - s_firstAppend;
    }
    // Synchronize packet presentation timing every time window
    if (fromStart > s_lastSec + kTimeWindow) {
      // Update the last second to the current time plus the time window
      s_lastSec += kTimeWindow;
      // Update the time difference to synchronize with the packet presentation time
      s_ptsDiff = fromStart - s_pktPts;
    }
  }

  if (collectPerformanceStats && g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
    // Measure total pacer time based on calculated pacing duration.
    const uint32_t pacingEnd = LiGetMillis();
    m_ActiveWndVideoStats.totalPacerTime += pacingEnd - pacingStart;
  }

  // Update the timestamp of the last packet append
  s_lastTime = now;

  if (collectPerformanceStats && g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
    // Track the total number of bytes received by the decoding unit.
    total_bytes += decodeUnit->fullLength;

    // Start performance stats collection if this is the first measured frame.
    if (!m_LastFrameNumber) {
      m_ActiveWndVideoStats.measurementStartTimestamp = LiGetMillis();
      m_LastFrameNumber = decodeUnit->frameNumber;
    } else {
      // Any frame number greater than the last frame number + 1 represents a dropped frame.
      // Frame counters can reset or wrap. Treat non-increasing values as a new
      // baseline instead of allowing unsigned underflow into diagnostic counters.
      if (decodeUnit->frameNumber > m_LastFrameNumber) {
        const uint32_t missingFrames = decodeUnit->frameNumber - m_LastFrameNumber - 1;
        m_ActiveWndVideoStats.networkDroppedFrames += missingFrames;
        m_ActiveWndVideoStats.totalFrames += missingFrames;
      }
      m_LastFrameNumber = decodeUnit->frameNumber;
    }

    const uint32_t nowMs = LiGetMillis();

    // Flip the performance stats window roughly every second.
    if (m_ActiveWndVideoStats.measurementStartTimestamp != 0 &&
        nowMs > m_ActiveWndVideoStats.measurementStartTimestamp &&
        nowMs - m_ActiveWndVideoStats.measurementStartTimestamp > 1000) {
      const uint32_t statsIntervalMs = nowMs - m_ActiveWndVideoStats.measurementStartTimestamp;
      const uint64_t audioBytesReceived =
        g_Instance->m_AudioBytesReceived.exchange(0, std::memory_order_relaxed);
      const uint64_t audioBytesOutput =
        g_Instance->m_AudioBytesOutput.exchange(0, std::memory_order_relaxed);
      const float audioBitrateKbps = statsIntervalMs > 0
        ? (static_cast<float>(audioBytesReceived) * 8.0f) / statsIntervalMs
        : 0.0f;
      const float audioOutputBitrateKbps = statsIntervalMs > 0
        ? (static_cast<float>(audioBytesOutput) * 8.0f) / statsIntervalMs
        : 0.0f;

      // Transfer the completed measurement window to the statistics worker.
      // The video callback only snapshots counters and resets its next window.
      PerformanceStatsSnapshot snapshot{};
      snapshot.previousWindow = m_LastWndVideoStats;
      snapshot.activeWindow = m_ActiveWndVideoStats;
      snapshot.intervalMs = statsIntervalMs;
      snapshot.videoBytes = total_bytes;
      snapshot.audioBytesReceived = audioBytesReceived;
      snapshot.audioBytesOutput = audioBytesOutput;
      snapshot.generation = g_Instance->m_PerformanceStatsGeneration.load(std::memory_order_relaxed);
      {
        std::lock_guard<std::mutex> lock(g_Instance->m_PerformanceStatsMutex);
        if (!g_Instance->m_PerformanceStatsThreadStop &&
            g_Instance->m_PerformanceStatsThreadStarted &&
            g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
          g_Instance->m_PerformanceStatsSnapshot = snapshot;
          g_Instance->m_PerformanceStatsSnapshotPending = true;
          g_Instance->m_PerformanceStatsChanged.notify_one();
        }
      }

      total_bytes = 0;
      memcpy(&m_LastWndVideoStats, &m_ActiveWndVideoStats, sizeof(m_ActiveWndVideoStats));
      memset(&m_ActiveWndVideoStats, 0, sizeof(m_ActiveWndVideoStats));
      m_ActiveWndVideoStats.measurementStartTimestamp = LiGetMillis();
    }
  }

  if (collectPerformanceStats && g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
    // Accumulate host processing latency only for the statistics overlay.
    if (decodeUnit->frameHostProcessingLatency != 0) {
      if (m_ActiveWndVideoStats.minHostProcessingLatency != 0) {
        m_ActiveWndVideoStats.minHostProcessingLatency =
          MIN(m_ActiveWndVideoStats.minHostProcessingLatency, decodeUnit->frameHostProcessingLatency);
      } else {
        m_ActiveWndVideoStats.minHostProcessingLatency = decodeUnit->frameHostProcessingLatency;
      }
      m_ActiveWndVideoStats.framesWithHostProcessingLatency += 1;
    }

    m_ActiveWndVideoStats.maxHostProcessingLatency =
      MAX(m_ActiveWndVideoStats.maxHostProcessingLatency, decodeUnit->frameHostProcessingLatency);
    m_ActiveWndVideoStats.totalHostProcessingLatency += decodeUnit->frameHostProcessingLatency;

    if (captureTimingLatencyValid) {
      if (m_ActiveWndVideoStats.framesWithCaptureTimingLatency == 0 ||
          captureTimingLatencyUs < m_ActiveWndVideoStats.minCaptureTimingLatencyUs) {
        m_ActiveWndVideoStats.minCaptureTimingLatencyUs = captureTimingLatencyUs;
      }
      m_ActiveWndVideoStats.maxCaptureTimingLatencyUs =
        MAX(m_ActiveWndVideoStats.maxCaptureTimingLatencyUs, captureTimingLatencyUs);
      if (std::numeric_limits<uint64_t>::max() - m_ActiveWndVideoStats.totalCaptureTimingLatencyUs >= captureTimingLatencyUs) {
        m_ActiveWndVideoStats.totalCaptureTimingLatencyUs += captureTimingLatencyUs;
        m_ActiveWndVideoStats.framesWithCaptureTimingLatency++;
      }
    }

    m_ActiveWndVideoStats.receivedFrames++;
    m_ActiveWndVideoStats.totalFrames++;
  }

  // Create an ElementaryMediaPacket and start decoding with the decoded video data
  samsung::wasm::ElementaryMediaPacket pkt {
    s_pktPts, // presentation timestamp
    s_pktPts, // decoding timestamp
    s_frameDuration, // packet duration
    decodeUnit->frameType == FRAME_TYPE_IDR, // packet of frame type
    offset, // packet size
    s_DecodeBuffer.data(), // pointer to packet payload
    s_Width, // packet of width
    s_Height, // packet of height
    s_Framerate, // packet of framerate numerator
    1, // packet of framerate denominator
    g_Instance->m_VideoSessionId.load() // session identifier
  };

  if (collectPerformanceStats && g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
    // Track time spent reassembling and decoding this frame.
    m_ActiveWndVideoStats.totalReassemblyTime +=
      (uint32_t)MAX(0, (int32_t)((decodeUnit->enqueueTimeUs - decodeUnit->receiveTimeUs) / 1000));
    m_ActiveWndVideoStats.totalDecodeTime +=
      (uint32_t)MAX(0, (int32_t)((LiGetMicroseconds() - decodeUnit->enqueueTimeUs) / 1000));
    m_ActiveWndVideoStats.decodedFrames++;
  }

  // Attempt to append the packet to the video track for rendering.
  uint32_t beforeRender = 0;
  if (collectPerformanceStats && g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
    beforeRender = LiGetMillis();
  }

  if (g_Instance->m_VideoTrack.AppendPacket(pkt)) {
    // Increment packet timestamp for next frame.
    s_pktPts += s_frameDuration;
    if (collectPerformanceStats && g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
      const uint32_t afterRender = LiGetMillis();
      m_ActiveWndVideoStats.totalRenderTime += afterRender - beforeRender;
      m_ActiveWndVideoStats.renderedFrames++;
    }
  } else {
    ClLogMessage("Append video packet failed\n");
    return DR_NEED_IDR;
  }

  return DR_OK;
}

void MoonlightInstance::AddVideoStats(VIDEO_STATS& src, VIDEO_STATS& dst) {
  // Statistics are best-effort diagnostics. Missing or inconsistent measurements
  // must never abort the video callback or affect the streaming session.
  dst.receivedFrames += src.receivedFrames;
  dst.decodedFrames += src.decodedFrames;
  dst.renderedFrames += src.renderedFrames;
  dst.totalFrames += src.totalFrames;
  dst.networkDroppedFrames += src.networkDroppedFrames;
  dst.totalReassemblyTime += src.totalReassemblyTime;
  dst.totalDecodeTime += src.totalDecodeTime;
  dst.totalPacerTime += src.totalPacerTime;
  dst.totalRenderTime += src.totalRenderTime;

  if (src.minHostProcessingLatency != 0) {
    dst.minHostProcessingLatency = dst.minHostProcessingLatency == 0
      ? src.minHostProcessingLatency
      : MIN(dst.minHostProcessingLatency, src.minHostProcessingLatency);
  }
  dst.maxHostProcessingLatency = MAX(dst.maxHostProcessingLatency, src.maxHostProcessingLatency);
  dst.totalHostProcessingLatency += src.totalHostProcessingLatency;
  dst.framesWithHostProcessingLatency += src.framesWithHostProcessingLatency;

  if (src.framesWithCaptureTimingLatency > 0) {
    if (dst.framesWithCaptureTimingLatency == 0 ||
        src.minCaptureTimingLatencyUs < dst.minCaptureTimingLatencyUs) {
      dst.minCaptureTimingLatencyUs = src.minCaptureTimingLatencyUs;
    }
    dst.maxCaptureTimingLatencyUs =
      MAX(dst.maxCaptureTimingLatencyUs, src.maxCaptureTimingLatencyUs);
    if (std::numeric_limits<uint64_t>::max() - dst.totalCaptureTimingLatencyUs >= src.totalCaptureTimingLatencyUs) {
      dst.totalCaptureTimingLatencyUs += src.totalCaptureTimingLatencyUs;
      dst.framesWithCaptureTimingLatency += src.framesWithCaptureTimingLatency;
    }
  }

  uint32_t rtt = 0;
  uint32_t rttVariance = 0;
  if (LiGetEstimatedRttInfo(&rtt, &rttVariance) && rtt > 0) {
    dst.lastRtt = rtt;
    dst.lastRttVariance = rttVariance;
  } else {
    dst.lastRtt = 0;
    dst.lastRttVariance = 0;
  }

  const uint32_t now = LiGetMillis();
  if (dst.measurementStartTimestamp == 0 ||
      (src.measurementStartTimestamp != 0 &&
       src.measurementStartTimestamp < dst.measurementStartTimestamp)) {
    dst.measurementStartTimestamp = src.measurementStartTimestamp;
  }

  const uint32_t elapsedMs = dst.measurementStartTimestamp != 0 &&
    now >= dst.measurementStartTimestamp ? now - dst.measurementStartTimestamp : 0;
  if (elapsedMs > 0) {
    const float elapsedSeconds = static_cast<float>(elapsedMs) / 1000.0f;
    dst.totalFps = static_cast<float>(dst.totalFrames) / elapsedSeconds;
    dst.receivedFps = static_cast<float>(dst.receivedFrames) / elapsedSeconds;
    dst.decodedFps = static_cast<float>(dst.decodedFrames) / elapsedSeconds;
    dst.renderedFps = static_cast<float>(dst.renderedFrames) / elapsedSeconds;
  } else {
    dst.totalFps = dst.receivedFps = dst.decodedFps = dst.renderedFps = 0.0f;
  }
}

void MoonlightInstance::FormatVideoSessionInfo(char* output, int length) {
  if (output == nullptr || length <= 0) return;
  output[0] = '\0';
  int offset = 0;
  auto append = [&](const char* format, auto... args) -> bool {
    if (offset < 0 || offset >= length) return false;
    const int remaining = length - offset;
    const int written = snprintf(output + offset, static_cast<size_t>(remaining), format, args...);
    if (written < 0 || written >= remaining) {
      output[length - 1] = '\0';
      return false;
    }
    offset += written;
    return true;
  };

  const char* videoCodec = "UNKNOWN";
  std::string videoCodecStorage;
  switch (s_VideoFormat) {
    case VIDEO_FORMAT_H264:
      videoCodecStorage = s_H264LevelName.empty() ? "H.264" : "H.264 L" + s_H264LevelName;
      videoCodec = videoCodecStorage.c_str();
      break;
    case VIDEO_FORMAT_H265:
      videoCodec = "HEVC";
      break;
    case VIDEO_FORMAT_H265_MAIN10:
      videoCodec = LiGetCurrentHostDisplayHdrMode() ? "HEVC 10-bit HDR" : "HEVC 10-bit SDR";
      break;
    case VIDEO_FORMAT_AV1_MAIN8:
      videoCodec = "AV1";
      break;
    case VIDEO_FORMAT_AV1_MAIN10:
      videoCodec = LiGetCurrentHostDisplayHdrMode() ? "AV1 10-bit HDR" : "AV1 10-bit SDR";
      break;
    default:
      break;
  }
  append("Video stream: %ux%u (Codec: %s)\n",
    s_Width, s_Height, videoCodec);

  const bool audioEnabled =
    g_Instance != nullptr && g_Instance->m_AudioBackend != AudioBackend::Disabled;
  if (!audioEnabled) {
    append("Audio stream: -\n");
    return;
  }

  const int registeredAudioCodec = g_Instance->m_AudioTrackCodec.load();
  const int channels = g_Instance->m_AudioTrackChannels.load();
  const char* audioCodec = registeredAudioCodec == kAudioTrackCodecPcm ? "PCM" :
    registeredAudioCodec == kAudioTrackCodecOpus ? "OPUS" :
    registeredAudioCodec == kAudioTrackCodecAc3 ? "AC-3" :
    registeredAudioCodec == kAudioTrackCodecEac3 ? "E-AC-3" : "UNKNOWN";
  const char* layout = channels == 2 ? "Stereo" :
    channels == 6 ? "5.1" : channels == 8 ? "7.1" : "-";
  const int activeDecodingMode = g_Instance->m_AudioTrackDecodingMode.load();
  const char* decodingMode = activeDecodingMode == 1 ? "Hardware" :
    activeDecodingMode == 2 ? "Software" : "Unknown";
  const bool highQualityRequested = LiGetRequestedAudioQuality() == 1;
  const int hostReportedQuality = LiGetHostReportedAudioQuality();
  const char* qualityMarker = highQualityRequested
    ? (hostReportedQuality == 1 ? "|HQG" : (hostReportedQuality < 0 ? "|HQ" : ""))
    : "";
  append("Audio stream: %s%s [%s] (%s, %d channels)\n",
    audioCodec, qualityMarker, decodingMode, layout, channels);
  const bool inputIsAc3 = LiIsAc3AudioNegotiated();
  const bool inputIsEac3 = LiIsEac3AudioNegotiated();
  const int inputCodec = inputIsEac3 ? kAudioTrackCodecEac3 :
    inputIsAc3 ? kAudioTrackCodecAc3 : kAudioTrackCodecOpus;
  if (registeredAudioCodec != kAudioTrackCodecUnknown &&
      inputCodec != registeredAudioCodec) {
    const char* audioInputCodec = inputIsEac3 ? "E-AC-3" :
      inputIsAc3 ? "AC-3" : "OPUS";
    append("Audio input: %s\n", audioInputCodec);
  }
}

void MoonlightInstance::FormatVideoStats(VIDEO_STATS& stats, char* output, int length) {
  if (output == nullptr || length <= 0) return;
  output[0] = '\0';
  int offset = 0;
  auto append = [&](const char* format, auto... args) -> bool {
    if (offset < 0 || offset >= length) return false;
    const int remaining = length - offset;
    const int written = snprintf(output + offset, static_cast<size_t>(remaining), format, args...);
    if (written < 0 || written >= remaining) {
      output[length - 1] = '\0';
      return false;
    }
    offset += written;
    return true;
  };

  const bool audioEnabled =
    g_Instance != nullptr && g_Instance->m_AudioBackend != AudioBackend::Disabled;
  const bool opusToDolbyFallback = audioEnabled &&
    g_Instance->m_OpusToDolbyTranscode.load();

  if (stats.receivedFps > 0 && std::isfinite(stats.receivedFps)) {
    if (std::isfinite(stats.totalFps) && stats.totalFps >= 0) {
      append("Video FPS: %.2f\n", stats.totalFps);
    } else {
      append("Video FPS: -\n");
    }

    const float audioBitrate = opusToDolbyFallback
      ? stats.receivedAudioOutputBitrateKbps : stats.receivedAudioBitrateKbps;
    if (audioEnabled && std::isfinite(audioBitrate) && audioBitrate >= 0) {
      append("Audio bitrate: %.0f kbps\n", audioBitrate);
      if (opusToDolbyFallback &&
          std::isfinite(stats.receivedAudioBitrateKbps) &&
          stats.receivedAudioBitrateKbps >= 0) {
        append("Audio input bitrate: %.0f kbps\n", stats.receivedAudioBitrateKbps);
      }
    } else if (audioEnabled) {
      append("Audio bitrate: -\n");
    }
    if (opusToDolbyFallback) {
      append("Audio transcode: %.2f ms avg\n",
        g_Instance->m_OpusDolbyTranscodeLatencyMs.load(std::memory_order_relaxed));
    }

    if (audioEnabled) {
      append("Audio FEC: %u recovered · %u failed · %u out-of-order\n",
        s_AudioFecWindowStats.recoveredPackets,
        s_AudioFecWindowStats.failedBlocks,
        s_AudioFecWindowStats.outOfOrderPackets);
    } else {
      append("Audio FEC: -\n");
    }

    char receivedFps[24], decodedFps[24], renderedFps[24];
    snprintf(receivedFps, sizeof(receivedFps), "%.2f",
      std::isfinite(stats.receivedFps) && stats.receivedFps >= 0 ? stats.receivedFps : 0.0);
    if (!std::isfinite(stats.decodedFps) || stats.decodedFps < 0) {
      snprintf(decodedFps, sizeof(decodedFps), "-");
    } else {
      snprintf(decodedFps, sizeof(decodedFps), "%.2f", stats.decodedFps);
    }
    if (!std::isfinite(stats.renderedFps) || stats.renderedFps < 0) {
      snprintf(renderedFps, sizeof(renderedFps), "-");
    } else {
      snprintf(renderedFps, sizeof(renderedFps), "%.2f", stats.renderedFps);
    }
    append("Frame rates: %s Recv | %s Dec | %s Accepted\n",
      receivedFps, decodedFps, renderedFps);

    if (std::isfinite(stats.receivedBitrate) && stats.receivedBitrate >= 0) {
      append("Incoming bitrate from network: %.2f Mbps\n", stats.receivedBitrate);
    } else {
      append("Incoming bitrate from network: -\n");
    }
  }

  if (stats.renderedFrames != 0) {
    char rttBuffer[64];
    const char* rttString = "N/A";
    if (stats.lastRtt > 0) {
      snprintf(rttBuffer, sizeof(rttBuffer), "%u ms (variance: %u ms)",
        stats.lastRtt, stats.lastRttVariance);
      rttString = rttBuffer;
    }

    if (stats.totalFrames > 0 && stats.networkDroppedFrames <= stats.totalFrames) {
      append("Frames missing from stream: %.2f%%\n",
        100.0 * static_cast<double>(stats.networkDroppedFrames) /
        static_cast<double>(stats.totalFrames));
    } else {
      append("Frames missing from stream: -\n");
    }
    append("Average network latency: %s\n", rttString);

    if (stats.decodedFrames > 0) {
      append("Average decoding time: %.2f ms\n",
        static_cast<double>(stats.totalDecodeTime) / stats.decodedFrames);
    } else {
      append("Average decoding time: -\n");
    }
    if (stats.renderedFrames > 0) {
      append("Average frame queue delay: %.2f ms\n",
        static_cast<double>(stats.totalPacerTime) / stats.renderedFrames);
      append("Average renderer submit time: %.2f ms\n",
        static_cast<double>(stats.totalRenderTime) / stats.renderedFrames);
    } else {
      append("Average frame queue delay: -\n");
      append("Average renderer submit time: -\n");
    }
  }
}

void* MoonlightInstance::PerformanceStatsThreadFunc(void* context) {
  MoonlightInstance* instance = static_cast<MoonlightInstance*>(context);
  uint32_t lastGeneration = UINT32_MAX;

  for (;;) {
    PerformanceStatsSnapshot snapshot{};
    {
      std::unique_lock<std::mutex> lock(instance->m_PerformanceStatsMutex);
      instance->m_PerformanceStatsChanged.wait(lock, [&]() {
        return instance->m_PerformanceStatsThreadStop ||
          instance->m_PerformanceStatsSnapshotPending;
      });
      if (instance->m_PerformanceStatsThreadStop) {
        return nullptr;
      }
      snapshot = instance->m_PerformanceStatsSnapshot;
      instance->m_PerformanceStatsSnapshotPending = false;
    }

    // If a disable request arrives during a snapshot, let the current worker
    // pass finish before the UI is told that the overlay has been hidden.
    // Once TogglePerformanceStats() returns with stats disabled, no worker
    // calculations remain in flight.
    std::lock_guard<std::mutex> workerLock(instance->m_PerformanceStatsWorkerMutex);

    auto snapshotIsCurrent = [&]() {
      return instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed) &&
        instance->m_PerformanceStatsGeneration.load(std::memory_order_relaxed) ==
          snapshot.generation;
    };
    auto postIfCurrent = [&](const std::string& message) {
      std::lock_guard<std::mutex> lock(instance->m_PerformanceStatsDispatchMutex);
      if (
          !instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed) ||
          instance->m_PerformanceStatsGeneration.load(std::memory_order_relaxed) !=
            snapshot.generation) {
        return false;
      }
      PostToJsAsync(message);
      return true;
    };
    if (!snapshotIsCurrent()) {
      continue;
    }

    // Reset cumulative FEC baselines on each enable/disable transition.
    if (lastGeneration != snapshot.generation) {
      lastGeneration = snapshot.generation;
      s_AudioFecStatsBaselineValid = false;
      s_AudioFecWindowStats = {};
    }
    if (!snapshotIsCurrent()) continue;
    UpdateAudioFecWindowStats();
    if (!snapshotIsCurrent()) continue;

    VIDEO_STATS stats{};
    stats.receivedBitrate = snapshot.intervalMs > 0
      ? (static_cast<double>(snapshot.videoBytes) * 8.0) /
        (static_cast<double>(snapshot.intervalMs) * 1000.0)
      : 0.0;
    AddVideoStats(snapshot.previousWindow, stats);
    AddVideoStats(snapshot.activeWindow, stats);
    stats.receivedAudioBitrateKbps = snapshot.intervalMs > 0
      ? (static_cast<float>(snapshot.audioBytesReceived) * 8.0f) / snapshot.intervalMs
      : 0.0f;
    stats.receivedAudioOutputBitrateKbps = snapshot.intervalMs > 0
      ? (static_cast<float>(snapshot.audioBytesOutput) * 8.0f) / snapshot.intervalMs
      : 0.0f;

    if (!snapshotIsCurrent()) continue;
    if (!instance->m_PerformanceStatsSessionInfoSent.load(std::memory_order_relaxed)) {
      char sessionInfo[1024] = {};
      FormatVideoSessionInfo(sessionInfo, sizeof(sessionInfo));
      CAPTURE_TIMING_INFO captureTimingInfo = {};
      const bool captureTimingSupported =
        LiGetCaptureTimingInfo(&captureTimingInfo) && captureTimingInfo.supported;
      const std::string sessionInfoMessage =
        std::string("StatsSessionInfoMsg: ") +
        (captureTimingSupported ? "1\n" : "0\n") +
        sessionInfo;
      if (!postIfCurrent(sessionInfoMessage)) continue;
      instance->m_PerformanceStatsSessionInfoSent.store(true, std::memory_order_relaxed);
    }

    std::fill(s_StatString.begin(), s_StatString.end(), '\0');
    FormatVideoStats(stats, s_StatString.data(), static_cast<int>(s_StatString.size()));
    if (!snapshotIsCurrent()) continue;
    if (!postIfCurrent(std::string("StatMsg: ") + s_StatString.data())) continue;

    if (stats.framesWithHostProcessingLatency > 0) {
      char hostLatencyMessage[128];
      const int hostLatencyMessageLength = snprintf(
        hostLatencyMessage, sizeof(hostLatencyMessage),
        "HostLatencyMsg: %.1f,%.1f,%.1f",
        (float)stats.minHostProcessingLatency / 10,
        (float)stats.maxHostProcessingLatency / 10,
        (float)stats.totalHostProcessingLatency / 10 /
          stats.framesWithHostProcessingLatency
      );
      if (snapshotIsCurrent() && hostLatencyMessageLength > 0 &&
          hostLatencyMessageLength < (int)sizeof(hostLatencyMessage)) {
        if (!postIfCurrent(hostLatencyMessage)) continue;
      }
    }

    const uint64_t captureTimingAverageUs =
      stats.framesWithCaptureTimingLatency > 0
        ? stats.totalCaptureTimingLatencyUs / stats.framesWithCaptureTimingLatency
        : 0;
    char graphMessage[256];
    const int graphMessageLength = snprintf(
      graphMessage, sizeof(graphMessage),
      "GraphMsg: %u,%u,%u,%u,%u,%u,%llu,%llu,%llu,%llu",
      stats.lastRtt,
      stats.lastRttVariance,
      snapshot.activeWindow.networkDroppedFrames,
      s_AudioFecWindowStats.recoveredPackets,
      s_AudioFecWindowStats.failedBlocks,
      s_AudioFecWindowStats.outOfOrderPackets,
      stats.framesWithCaptureTimingLatency,
      static_cast<unsigned long long>(stats.minCaptureTimingLatencyUs),
      static_cast<unsigned long long>(stats.maxCaptureTimingLatencyUs),
      static_cast<unsigned long long>(captureTimingAverageUs)
    );
    if (snapshotIsCurrent() && graphMessageLength > 0 &&
        graphMessageLength < (int)sizeof(graphMessage)) {
      if (!postIfCurrent(graphMessage)) continue;
    }

    const bool hasStatisticsValues =
      stats.receivedFrames > 0 ||
      stats.decodedFrames > 0 ||
      stats.renderedFrames > 0 ||
      stats.totalFrames > 0 ||
      stats.networkDroppedFrames > 0 ||
      stats.lastRtt > 0 ||
      stats.framesWithHostProcessingLatency > 0 ||
      stats.framesWithCaptureTimingLatency > 0 ||
      snapshot.audioBytesReceived > 0;
    if (snapshotIsCurrent()) {
      if (!postIfCurrent(std::string("StatsSnapshotMsg: ") +
          (hasStatisticsValues ? "1" : "0"))) continue;
    }
  }
}

void MoonlightInstance::TogglePerformanceStats() {
  // Keep concurrent UI toggles ordered, but publish a hide request before
  // waiting for an in-flight statistics worker pass to drain.
  std::lock_guard<std::mutex> toggleLock(m_PerformanceStatsToggleMutex);
  const bool enabled = !m_PerformanceStatsEnabled.load(std::memory_order_relaxed);

  if (enabled) {
    // Enabling is serialized with the worker so an older snapshot cannot run
    // concurrently with the new collection generation.
    std::lock_guard<std::mutex> workerLock(m_PerformanceStatsWorkerMutex);
    {
      std::lock_guard<std::mutex> dispatchLock(m_PerformanceStatsDispatchMutex);
      std::lock_guard<std::mutex> stateLock(m_PerformanceStatsMutex);
      m_PerformanceStatsGeneration.fetch_add(1, std::memory_order_relaxed);
      m_PerformanceStatsEnabled.store(true, std::memory_order_relaxed);
      m_PerformanceStatsSnapshotPending = false;
    }
    m_PerformanceStatsCallbackState.store(0x80000000u, std::memory_order_release);
    LiSetPerformanceStatsEnabled(true);
    PostToJs("StatsStateMsg: 1");

    if (!StartPerformanceStatsThread()) {
      {
        std::lock_guard<std::mutex> dispatchLock(m_PerformanceStatsDispatchMutex);
        std::lock_guard<std::mutex> stateLock(m_PerformanceStatsMutex);
        m_PerformanceStatsEnabled.store(false, std::memory_order_relaxed);
        m_PerformanceStatsGeneration.fetch_add(1, std::memory_order_relaxed);
        m_PerformanceStatsSnapshotPending = false;
        s_PerformanceStatsCollecting.store(false, std::memory_order_relaxed);
      }
      DisableAndDrainPerformanceStatsCallbacks();
      LiSetPerformanceStatsEnabled(false);
      PostToJs("StatsStateMsg: 0");
      PostToJs("NoStatMsg: ");
      ClLogMessage("Unable to start the performance statistics worker\n");
      m_PerformanceStatsChanged.notify_all();
      return;
    }

    m_PerformanceStatsChanged.notify_all();
    return;
  }

  // Disable collection first. The worker's generation checks now prevent any
  // further calculations from being published; then wait for its current pass
  // to finish before telling the UI that the overlay is hidden.
  {
    std::lock_guard<std::mutex> dispatchLock(m_PerformanceStatsDispatchMutex);
    std::lock_guard<std::mutex> stateLock(m_PerformanceStatsMutex);
    m_PerformanceStatsGeneration.fetch_add(1, std::memory_order_relaxed);
    m_PerformanceStatsEnabled.store(false, std::memory_order_relaxed);
    m_PerformanceStatsSnapshotPending = false;
    s_PerformanceStatsCollecting.store(false, std::memory_order_relaxed);
  }
  DisableAndDrainPerformanceStatsCallbacks();
  LiSetPerformanceStatsEnabled(false);
  {
    std::lock_guard<std::mutex> workerLock(m_PerformanceStatsWorkerMutex);
  }
  m_PerformanceStatsChanged.notify_all();
  PostToJs("StatsStateMsg: 0");
  PostToJs("NoStatMsg: ");
}

bool MoonlightInstance::WaitFor(std::condition_variable* variable, std::function<bool()> condition, std::chrono::milliseconds timeout) {
  std::unique_lock<std::mutex> lock(m_Mutex);
  variable->wait_for(lock, timeout, [&]() { return m_ConnectionCancelled.load() || condition(); });
  return !m_ConnectionCancelled.load() && condition();
}

int MoonlightInstance::MediaSetupWaitFailed(const char* step) {
  if (g_Instance->m_ConnectionCancelled) {
    ClLogMessage("Connection cancelled during %s wait\n", step);
    return -1;
  }
  ClLogMessage("Timed out after %lld ms during %s wait\n", (long long)kMediaSetupTimeout.count(), step);
  return ERROR_VIDEO_SETUP_FAILED;
}

DECODER_RENDERER_CALLBACKS MoonlightInstance::s_DrCallbacks = {
  .setup = MoonlightInstance::VidDecSetup,
  .cleanup = MoonlightInstance::VidDecCleanup,
  .submitDecodeUnit = MoonlightInstance::VidDecSubmitDecodeUnit,
  .capabilities = CAPABILITY_SLICES_PER_FRAME(4),
};
