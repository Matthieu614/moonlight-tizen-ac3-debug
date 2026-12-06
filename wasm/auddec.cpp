#include "moonlight_wasm.hpp"

#include <chrono>

#include <emscripten.h>

#include "samsung/wasm/elementary_media_packet.h"
#include "dolby_decoder.hpp"
#include "opus_dolby_transcoder.hpp"
#include "avsync_probe.hpp"

using std::chrono_literals::operator""s;
using std::chrono_literals::operator""ms;
using TimeStamp = samsung::wasm::Seconds;

#define MAX_CHANNEL_COUNT 8
#define FRAME_SIZE 240

static constexpr TimeStamp kAudioBufferMargin = 100ms;

// Number of decoded frames kept in the Web Audio slot pool. Frames are handed to the main
// thread by pointer, so a slot must stay untouched long enough for the scheduler to read it.
// The pool covers well over a second of audio, because a slot that is overwritten before the
// main thread got to it is played as the audio of a later frame rather than being skipped.
static constexpr int kAudioSlotCount = 128;

// Largest number of samples per channel the Web Audio slot pool can hold. The RTSP negotiation
// never asks for more than 10 ms of audio per packet, which is 480 samples at 48 kHz. This is
// also the distance between the channels of a frame, as the samples are stored per channel.
static constexpr size_t kAudioSlotStride = 480;

// Largest decoded frame the Web Audio slot pool can hold, over all of the possible channels
static constexpr size_t kAudioSlotElements = kAudioSlotStride * MAX_CHANNEL_COUNT;

// Jitter buffer target used by the Web Audio backend when the user has not selected one
static constexpr int kDefaultAudioJitterMs = 100;
static constexpr TimeStamp kDolbyFrameDuration = 32ms;

static std::vector<opus_int16> s_DecodeBuffer;

static DolbySoftwareDecoder s_DolbyDecoder;
static OpusDolbyTranscoder s_OpusDolbyTranscoder;
static std::vector<std::vector<uint8_t>> s_EncodedDolbyPackets;
static int s_OpusDolbyTranscodeErrors = 0;
static std::vector<int16_t> s_DolbyPcm;
static bool s_DolbyDecoderInitialized = false;
static bool s_DolbyDecoderInitializationFailed = false;
static int s_DolbyDecodeErrors = 0;

static TimeStamp s_frameDuration;
static TimeStamp s_pktPts;
static TimeStamp s_estimatedAudioEnd;

static size_t s_samplesPerFrame;
static size_t s_channelCount;
static int s_sampleRate;

static std::chrono::time_point<std::chrono::steady_clock> s_firstAppend;

static bool s_hasFirstFrame = false;
static bool s_AudioSyncEnabled = false;

// Audio backend rendering the stream, latched when the audio stream is initialized so that
// the decoding callbacks cannot observe a backend change made while a stream is running
static AudioBackend s_AudioBackend = AudioBackend::Emss;

// Rotating pool of decoded frames for the Web Audio backend. This is statically allocated
// because the scheduler on the main thread reads a slot asynchronously, so the memory must
// stay valid for the lifetime of the application rather than that of a streaming session.
//
// The samples are stored per channel and already scaled to the -1.0 to 1.0 range that the Web
// Audio API expects, so the main thread only has to copy them into an audio buffer. Converting
// them here keeps that work on the audio thread, which is the one thread that Game Mode does
// not load with the video packets that are submitted to the elementary media pipeline.
static float s_AudioSlots[kAudioSlotCount][kAudioSlotElements];
static int s_AudioSlotIndex = 0;

// Interleaved samples of the frame that is being decoded, before it is split per channel
static opus_int16 s_AudioPcm[kAudioSlotElements];

// Index of the next frame handed to the scheduler, which reports the frames that never made
// it to the main thread as gaps in its statistics
static int s_AudioSequence = 0;

// Frames the Opus decoder rejected since the last time it was reported
static int s_AudioDecodeErrors = 0;

static inline TimeStamp FrameDuration(double samplesPerFrame, double sampleRate) {
  // Calculate the duration of a frame based on the number of samples per frame and the sample rate
  return TimeStamp(samplesPerFrame / sampleRate);
}

static bool InitializeDolbySoftwareDecoder(int audioConfiguration,
  const std::string& dolbyChannelLayout, bool audioSyncEnabled) {
  if (s_DolbyDecoderInitialized) {
    return true;
  }
  if (s_DolbyDecoderInitializationFailed || g_Instance == nullptr ||
      s_AudioBackend != AudioBackend::Emss) {
    return false;
  }

  s_channelCount = CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(audioConfiguration);
  if (!LiIsEac3AudioNegotiated() && s_channelCount == 8) {
    s_channelCount = 6;
  }
  s_sampleRate = 48000;
  s_frameDuration = kDolbyFrameDuration;

  const bool useBackSurround = dolbyChannelLayout != "Normal";
  if (!s_DolbyDecoder.Initialize(
        LiIsEac3AudioNegotiated(), static_cast<int>(s_channelCount), useBackSurround)) {
    s_DolbyDecoderInitializationFailed = true;
    MoonlightInstance::ClLogMessage("Failed to initialize FFmpeg %s software decoder\n",
      LiIsEac3AudioNegotiated() ? "E-AC-3" : "AC-3");
    return false;
  }

  s_DolbyDecoderInitialized = true;
  s_DolbyPcm.clear();
  s_DolbyDecodeErrors = 0;
  s_estimatedAudioEnd = 0s;
  s_hasFirstFrame = false;
  s_AudioSyncEnabled = audioSyncEnabled;
  MoonlightInstance::ClLogMessage("Initialized FFmpeg %s software decoder (%d output channels, 48 kHz PCM)\n",
    LiIsEac3AudioNegotiated() ? "E-AC-3" : "AC-3", static_cast<int>(s_channelCount));
  return true;
}

static void DecodeAndAppendPacket(samsung::wasm::ElementaryMediaTrack* track, samsung::wasm::SessionId session_id,
  OpusMSDecoder* decoder, const unsigned char* sampleData, int sampleLength) {
  int decodeLen;
  
  // Decode the incoming audio packet using Opus decoder
  decodeLen = opus_multistream_decode(
    decoder, sampleData, sampleLength,
    s_DecodeBuffer.data(), s_samplesPerFrame, 0
  );

  // Check if audio decoding failed
  if (decodeLen <= 0) {
    // Reset the buffer contents to zero when decoding fails
    s_DecodeBuffer.assign(s_DecodeBuffer.size(), 0);
    return;
  }

  avprobe::AudioPcm(s_DecodeBuffer.data(), decodeLen, static_cast<int>(s_channelCount), s_sampleRate, LiGetMicroseconds());

  // Calculate desired buffer size in bytes for decoded audio data
  size_t s_desiredBufferSize = sizeof(opus_int16) * decodeLen * s_channelCount;

  // Create an ElementaryMediaPacket and start decoding with the decoded audio data
  samsung::wasm::ElementaryMediaPacket pkt {
    s_pktPts, // presentation timestamp
    s_pktPts, // decoding timestamp
    s_frameDuration, // packet duration
    true, // bool value indicating if packet is a keyframe
    s_desiredBufferSize, // packet size
    s_DecodeBuffer.data(), // pointer to packet payload
    0, 0, 0, 1, // packet of width, height, framerate numerator and framerate denominator
    session_id // session identifier
  };

  // Attempt to append the packet to the audio track for rendering
  if (track->AppendPacket(pkt)) {
    avprobe::RecordAudio(s_pktPts.count());
    // If successful, update the presentation timestamp for the next packet
    s_pktPts += s_frameDuration;
  } else {
    MoonlightInstance::ClLogMessage("Append audio packet failed\n");
  }

  // Resize decode buffer if it's smaller than the desired size
  if (s_desiredBufferSize > s_DecodeBuffer.size()) {
    s_DecodeBuffer.resize(s_desiredBufferSize);
  }
}

static bool s_LoggedFirstOpusPassthroughPacket = false;

static void AppendOpusPassthroughPacket(samsung::wasm::ElementaryMediaTrack* track,
  samsung::wasm::SessionId session_id, const unsigned char* sampleData, int sampleLength) {
  samsung::wasm::ElementaryMediaPacket pkt {
    s_pktPts,
    s_pktPts,
    s_frameDuration,
    true,
    static_cast<size_t>(sampleLength),
    const_cast<unsigned char*>(sampleData),
    0, 0, 0, 1,
    session_id
  };

  if (track->AppendPacket(pkt)) {
    avprobe::RecordAudio(s_pktPts.count());
    s_pktPts += s_frameDuration;
    if (!s_LoggedFirstOpusPassthroughPacket) {
      MoonlightInstance::ClLogMessage("Opus passthrough: first compressed packet accepted by EMSS\n");
      s_LoggedFirstOpusPassthroughPacket = true;
    }
  } else {
    MoonlightInstance::ClLogMessage("Opus passthrough: EMSS rejected an audio packet\n");
  }
}

static void DecodeAndScheduleFrame(OpusMSDecoder* decoder, const unsigned char* sampleData, int sampleLength) {
  // Check if the Opus decoder failed to be created for this streaming session
  if (!decoder) {
    return;
  }

  // Decode the incoming audio packet using Opus decoder. The whole slot is offered to the
  // decoder rather than the negotiated frame size, so a packet that carries more audio than
  // the RTSP negotiation announced is still decoded instead of being rejected.
  int decodeLen = opus_multistream_decode(
    decoder, sampleData, sampleLength,
    s_AudioPcm, kAudioSlotStride, 0
  );

  // Check if audio decoding failed
  if (decodeLen <= 0) {
    // Report the rejected packets in batches, as logging every one of them from the audio
    // thread would cost more time than decoding them
    if (++s_AudioDecodeErrors % 100 == 1) {
      MoonlightInstance::ClLogMessage("The Opus decoder rejected %d audio packets, last with error %d\n",
        s_AudioDecodeErrors, decodeLen);
    }
    return;
  }

  avprobe::AudioPcm(s_AudioPcm, decodeLen, static_cast<int>(s_channelCount), s_sampleRate, LiGetMicroseconds());

  // Take the next slot of the pool so the scheduler still has time to read the previous ones
  float* slot = s_AudioSlots[s_AudioSlotIndex];

  // Split the interleaved samples per channel and scale them to the -1.0 to 1.0 range that
  // the Web Audio API expects, so the main thread only has to copy them out of the heap
  for (size_t channel = 0; channel < s_channelCount; channel++) {
    float* output = slot + channel * kAudioSlotStride;
    for (int sample = 0; sample < decodeLen; sample++) {
      output[sample] = s_AudioPcm[sample * s_channelCount + channel] / 32768.0f;
    }
  }

  // Advance to the next slot only once a frame was written, so a failed decode does not
  // consume the protection window that the already scheduled frames rely on
  s_AudioSlotIndex = (s_AudioSlotIndex + 1) % kAudioSlotCount;

  // Number this frame so the scheduler can report the ones that never reached the main thread
  int sequence = s_AudioSequence++;

  // Hand the decoded samples to the audio scheduler running on the main thread. This is
  // asynchronous, so the audio thread is never blocked waiting on the browser event loop.
  MAIN_THREAD_ASYNC_EM_ASM({
    if (typeof window['_audReceiveFrame'] === 'function') {
      window['_audReceiveFrame']($0, $1, $2, $3, $4, $5);
    }
  }, (int)(size_t)slot, decodeLen, (int)s_channelCount, s_sampleRate,
     (int)kAudioSlotStride, sequence);
}

int MoonlightInstance::AudDecInit(int audioConfiguration, POPUS_MULTISTREAM_CONFIGURATION opusConfig, void* context, int arFlags) {
  int rc;

  ClLogMessage("MoonlightInstance::AudDecInit\n");

  // Latch the audio backend selected for this streaming session
  s_AudioBackend = g_Instance->m_AudioBackend;

  // Skip creating the Opus decoder when the audio output is disabled, as every audio packet is discarded
  if (s_AudioBackend == AudioBackend::Disabled) {
    ClLogMessage("Audio output is disabled, so the audio stream will be discarded\n");
    return 0;
  }

  // Initialize packet timestamp and per-session audio bitrate counters.
  s_pktPts = 0s;
  avprobe::Reset(avprobe::AudioTrack());
  avprobe::Reset(avprobe::QueueTrack());
  avprobe::AudioInits().fetch_add(1, std::memory_order_relaxed);
  g_Instance->m_AudioBytesReceived.store(0, std::memory_order_relaxed);
  g_Instance->m_AudioBytesOutput.store(0, std::memory_order_relaxed);

  if (g_Instance->m_OpusToDolbyTranscode.load() &&
      s_AudioBackend == AudioBackend::Emss) {
    const int outputChannels = CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(g_Instance->m_AudioConfig);
    s_channelCount = static_cast<size_t>(outputChannels);
    s_sampleRate = 48000;
    s_samplesPerFrame = opusConfig->samplesPerFrame;
    s_frameDuration = FrameDuration(opusConfig->samplesPerFrame, opusConfig->sampleRate);
    if (!s_OpusDolbyTranscoder.Initialize(
          opusConfig, outputChannels,
          g_Instance->m_DolbyChannelLayout != "Normal", kOpusDolbyTranscodeEac3)) {
      ClLogMessage("Failed to initialize FFmpeg Opus-to-%s transcoder (%d channels)\n",
        kOpusDolbyTranscodeEac3 ? "E-AC-3" : "AC-3", outputChannels);
      return -1;
    }
    s_OpusDolbyTranscodeErrors = 0;
    s_estimatedAudioEnd = 0s;
    s_hasFirstFrame = false;
    s_AudioSyncEnabled = g_Instance->m_AudioSyncEnabled;
    const int outputFrameSamples = s_OpusDolbyTranscoder.GetOutputFrameSamples();
    if (outputFrameSamples <= 0) {
      ClLogMessage("FFmpeg %s encoder reported an invalid frame size\n",
        kOpusDolbyTranscodeEac3 ? "E-AC-3" : "AC-3");
      s_OpusDolbyTranscoder.Cleanup();
      return -1;
    }
    const double inputPacketDurationMs =
      1000.0 * opusConfig->samplesPerFrame / opusConfig->sampleRate;
    const double outputFrameDurationMs =
      1000.0 * outputFrameSamples / s_sampleRate;
    ClLogMessage("Initialized FFmpeg Opus decoder + %s encoder (%d channels, 48 kHz); "
      "Opus input: %d samples / %.2f ms, Dolby output: %d samples / %.2f ms\n",
      kOpusDolbyTranscodeEac3 ? "E-AC-3" : "AC-3", outputChannels,
      opusConfig->samplesPerFrame, inputPacketDurationMs,
      outputFrameSamples, outputFrameDurationMs);
    return 0;
  }

  // Native Dolby packets do not use the Opus decoder configuration.
  // Initialize their timing here and let FFmpeg decode only when Samsung reported
  // the negotiated Dolby codec as unsupported.
  if (s_AudioBackend == AudioBackend::Emss &&
      (LiIsAc3AudioNegotiated() || LiIsEac3AudioNegotiated())) {
    s_DolbyDecoderInitialized = false;
    s_DolbyDecoderInitializationFailed = false;
    s_DolbyPcm.clear();
    s_DolbyDecodeErrors = 0;
    s_channelCount = CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(g_Instance->m_AudioConfig);
    if (!LiIsEac3AudioNegotiated() && s_channelCount == 8) {
      s_channelCount = 6;
    }
    s_sampleRate = 48000;
    s_frameDuration = kDolbyFrameDuration;
    s_estimatedAudioEnd = 0s;
    s_hasFirstFrame = false;
    s_AudioSyncEnabled = g_Instance->m_AudioSyncEnabled;
    ClLogMessage("Initialized native Dolby audio input (%s, %d output channels); FFmpeg decode=%s\n",
      LiIsEac3AudioNegotiated() ? "E-AC-3" : "AC-3",
      static_cast<int>(s_channelCount),
      g_Instance->m_DolbySoftwareDecode.load() ? "enabled" : "disabled");
    return 0;
  }

  // Preserve the per-session Dolby decision made before the EMSS track was registered.
  s_DolbyDecoderInitialized = false;
  s_DolbyDecoderInitializationFailed = false;

  // Initialize samples per frame (240 or 480), channels count (2, 6, 8) and sample rate (48000)
  s_samplesPerFrame = opusConfig->samplesPerFrame;
  s_channelCount = opusConfig->channelCount;
  s_sampleRate = opusConfig->sampleRate;

  // Calculate buffer size in bytes for one decoded audio frame
  size_t s_bufferSize = sizeof(opus_int16) * s_samplesPerFrame * s_channelCount;

  // Resize the decode buffer based on the samples per frame and channels count
  s_DecodeBuffer.resize(s_bufferSize);

  // Calculate the frame duration based on the samples per frame (240) and sample rate (48000)
  s_frameDuration = FrameDuration(opusConfig->samplesPerFrame, opusConfig->sampleRate);

  // Create the Opus decoder with the provided configuration parameters
  g_Instance->m_OpusDecoder = opus_multistream_decoder_create(
    opusConfig->sampleRate, opusConfig->channelCount,
    opusConfig->streams, opusConfig->coupledStreams,
    opusConfig->mapping, &rc
  );

  // Initialize the estimated audio end time
  s_estimatedAudioEnd = 0s;

  // Flag indicating whether this is the first frame of audio to be decoded
  s_hasFirstFrame = false;
  s_LoggedFirstOpusPassthroughPacket = false;

  // Set the audio synchronization flag based on instance configuration
  s_AudioSyncEnabled = g_Instance->m_AudioSyncEnabled;

  // Prepare the audio scheduler when the Web Audio backend is selected
  if (s_AudioBackend == AudioBackend::WebAudio) {
    // Refuse to stream audio that cannot fit in a slot of the pool, as writing a larger
    // frame would corrupt the neighboring slots that are waiting to be scheduled
    if (s_samplesPerFrame > kAudioSlotStride || s_channelCount > MAX_CHANNEL_COUNT) {
      ClLogMessage("Decoded audio frames of %d samples over %d channels are too large for the Web Audio backend!\n",
        (int)s_samplesPerFrame, (int)s_channelCount);
      return -1;
    }

    // Report the audio format the RTSP negotiation settled on, so that a packet duration other
    // than the expected one can be told apart from the scheduler falling behind
    ClLogMessage("Negotiated %d samples per frame over %d channels at %d Hz, which is %.1f ms of audio per packet\n",
      (int)s_samplesPerFrame, (int)s_channelCount, s_sampleRate, s_frameDuration.count() * 1000.0);

    // Start writing decoded frames at the beginning of the slot pool
    s_AudioSlotIndex = 0;
    s_AudioSequence = 0;
    s_AudioDecodeErrors = 0;

    // Select the jitter buffer target requested by the user, or the default one when unset
    int audioJitterMs = g_Instance->m_AudioJitterMs > 0 ? g_Instance->m_AudioJitterMs : kDefaultAudioJitterMs;
    ClLogMessage("Selected the Web Audio backend with a jitter buffer of %d ms\n", audioJitterMs);

    // Publish the jitter buffer target to the audio scheduler in platform/audio.js
    MAIN_THREAD_ASYNC_EM_ASM({
      window['_mlAudioTargetMs'] = $0;
    }, audioJitterMs);
  } else {
    ClLogMessage("Selected the EMSS audio backend\n");
  }

  return 0;
}

void MoonlightInstance::AudDecCleanup(void) {
  s_OpusDolbyTranscoder.Cleanup();
  s_EncodedDolbyPackets.clear();
  s_OpusDolbyTranscodeErrors = 0;
  if (g_Instance != nullptr) {
    g_Instance->m_OpusToDolbyTranscode.store(false);
    g_Instance->m_OpusDolbyTranscodeLatencyMs.store(0.0, std::memory_order_relaxed);
  }
  s_DolbyDecoder.Cleanup();
  s_DolbyPcm.clear();
  s_DolbyDecoderInitialized = false;
  s_DolbyDecoderInitializationFailed = false;
  if (g_Instance != nullptr) {
    g_Instance->m_DolbySoftwareDecode.store(false);
  }

  // Stop the audio scheduler so it does not keep playing frames that were decoded
  // before the streaming session ended
  if (s_AudioBackend == AudioBackend::WebAudio) {
    MAIN_THREAD_ASYNC_EM_ASM({
      if (typeof window['stopAudioScheduler'] === 'function') {
        window['stopAudioScheduler']();
      }
    });
  }

  // Clear the decode buffer
  s_DecodeBuffer.clear();

  // Shrink the decode buffer to fit its contents
  s_DecodeBuffer.shrink_to_fit();
}

void MoonlightInstance::AudDecDecodeAndPlaySample(char* sampleData, int sampleLength) {
  const uint64_t probeArrivalUs = LiGetMicroseconds();
  // Count compressed payload bytes for a measured incoming audio bitrate in the stats overlay.
  if (g_Instance != nullptr && sampleLength > 0 &&
      g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed) &&
      g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
    g_Instance->m_AudioBytesReceived.fetch_add(static_cast<uint64_t>(sampleLength), std::memory_order_relaxed);
  }

  // Discard the audio packet without decoding it when the audio output is disabled
  if (s_AudioBackend == AudioBackend::Disabled) {
    return;
  }

  // Negotiated AC-3/E-AC-3 frames are either submitted as compressed passthrough
  // or decoded by FFmpeg when the user explicitly selects Software.
  if (LiIsAc3AudioNegotiated() || LiIsEac3AudioNegotiated()) {
    if (s_AudioBackend != AudioBackend::Emss || !g_Instance->m_AudioStarted) {
      return;
    }

    const char* codecName = LiIsEac3AudioNegotiated() ? "E-AC-3" : "AC-3";
    const TimeStamp packetPts = s_pktPts;
    s_pktPts += kDolbyFrameDuration;

    if (sampleData == nullptr || sampleLength <= 0) {
      return;
    }

    if (!s_hasFirstFrame) {
      s_firstAppend = std::chrono::steady_clock::now();
      s_hasFirstFrame = true;
    }

    auto now = std::chrono::steady_clock::now();
    TimeStamp ntp = now - s_firstAppend;
    if (s_AudioSyncEnabled && ntp + kAudioBufferMargin < s_estimatedAudioEnd) {
      ClLogMessage("Dropping %s packet to avoid audio overflow: PTS=%.03f NTP=%.03f\n",
        codecName, packetPts.count(), ntp.count());
      avprobe::CountDrop();
      return;
    }

    if (g_Instance->m_DolbySoftwareDecode.load()) {
      if (!InitializeDolbySoftwareDecoder(g_Instance->m_AudioConfig,
            g_Instance->m_DolbyChannelLayout, g_Instance->m_AudioSyncEnabled)) {
        return;
      }

      int decodedSamples = 0;
      if (!s_DolbyDecoder.Decode(
            reinterpret_cast<const uint8_t*>(sampleData), sampleLength,
            s_DolbyPcm, decodedSamples)) {
        if (++s_DolbyDecodeErrors % 100 == 1) {
          ClLogMessage("FFmpeg rejected %s audio packet (%d consecutive decode errors)\n",
            codecName, s_DolbyDecodeErrors);
        }
        return;
      }

      avprobe::AudioPcm(s_DolbyPcm.data(), decodedSamples, static_cast<int>(s_channelCount), s_sampleRate, probeArrivalUs);
      const TimeStamp decodedDuration = FrameDuration(decodedSamples, s_sampleRate);
      samsung::wasm::ElementaryMediaPacket pcmPacket {
        packetPts,
        packetPts,
        decodedDuration,
        true,
        s_DolbyPcm.size() * sizeof(int16_t),
        reinterpret_cast<unsigned char*>(s_DolbyPcm.data()),
        0, 0, 0, 1,
        g_Instance->m_AudioSessionId.load()
      };
      if (!g_Instance->m_AudioTrack.AppendPacket(pcmPacket)) {
        ClLogMessage("Append FFmpeg-decoded %s PCM packet failed\n", codecName);
        return;
      }

      avprobe::RecordAudio(packetPts.count());
      s_DolbyDecodeErrors = 0;
      s_pktPts = packetPts + decodedDuration;
      s_estimatedAudioEnd = std::max(s_estimatedAudioEnd, ntp) + decodedDuration;
      avprobe::RecordQueue((s_estimatedAudioEnd - ntp).count());
      return;
    }

    samsung::wasm::ElementaryMediaPacket compressedPacket {
      packetPts,
      packetPts,
      kDolbyFrameDuration,
      true,
      static_cast<size_t>(sampleLength),
      reinterpret_cast<unsigned char*>(sampleData),
      0, 0, 0, 1,
      g_Instance->m_AudioSessionId.load()
    };
    if (!g_Instance->m_AudioTrack.AppendPacket(compressedPacket)) {
      ClLogMessage("Append %s audio packet failed\n", codecName);
      return;
    }
    avprobe::RecordAudio(packetPts.count());

    s_estimatedAudioEnd = std::max(s_estimatedAudioEnd, ntp) + kDolbyFrameDuration;

    avprobe::RecordQueue((s_estimatedAudioEnd - ntp).count());
    return;
  }

  // If native Dolby was not negotiated, keep the Dolby output requirement by
  // decoding incoming Opus and encoding AC-3/E-AC-3 locally with FFmpeg.
  if (g_Instance->m_OpusToDolbyTranscode.load()) {
    if (s_AudioBackend != AudioBackend::Emss || !g_Instance->m_AudioStarted ||
        sampleData == nullptr || sampleLength <= 0) {
      return;
    }

    if (!s_hasFirstFrame) {
      s_firstAppend = std::chrono::steady_clock::now();
      s_hasFirstFrame = true;
    }
    const auto now = std::chrono::steady_clock::now();
    const TimeStamp ntp = now - s_firstAppend;
    if (s_AudioSyncEnabled && ntp + kAudioBufferMargin < s_estimatedAudioEnd) {
      avprobe::CountDrop();
      return;
    }

    const bool collectPerformanceStats =
      g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed) &&
      g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed);
    if (!s_OpusDolbyTranscoder.Transcode(
          reinterpret_cast<const uint8_t*>(sampleData), sampleLength,
          s_EncodedDolbyPackets, collectPerformanceStats)) {
      if (++s_OpusDolbyTranscodeErrors % 100 == 1) {
        ClLogMessage("FFmpeg Opus-to-%s transcoder failed (%d consecutive errors)\n",
          kOpusDolbyTranscodeEac3 ? "E-AC-3" : "AC-3", s_OpusDolbyTranscodeErrors);
      }
      return;
    }
    if (collectPerformanceStats &&
        g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
      g_Instance->m_OpusDolbyTranscodeLatencyMs.store(
        s_OpusDolbyTranscoder.GetAverageProcessingLatencyMs(),
        std::memory_order_relaxed);
    }

    // E-AC-3 frame duration is not the 32 ms used by native AC-3/E-AC-3
    // passthrough. Derive pacing from FFmpeg's actual encoder frame size so
    // EMSS receives timestamps and durations matching the encoded access units.
    const int outputFrameSamples = s_OpusDolbyTranscoder.GetOutputFrameSamples();
    if (outputFrameSamples <= 0) {
      return;
    }
    const TimeStamp encodedFrameDuration = FrameDuration(outputFrameSamples, s_sampleRate);

    for (const auto& encodedPacket : s_EncodedDolbyPackets) {
      if (encodedPacket.empty()) {
        continue;
      }
      const TimeStamp packetPts = s_pktPts;
      samsung::wasm::ElementaryMediaPacket dolbyPacket {
        packetPts,
        packetPts,
        encodedFrameDuration,
        true,
        encodedPacket.size(),
        const_cast<unsigned char*>(encodedPacket.data()),
        0, 0, 0, 1,
        g_Instance->m_AudioSessionId.load()
      };
      if (!g_Instance->m_AudioTrack.AppendPacket(dolbyPacket)) {
        ClLogMessage("Append FFmpeg-encoded %s packet failed\n",
          kOpusDolbyTranscodeEac3 ? "E-AC-3" : "AC-3");
        continue;
      }
      avprobe::RecordAudio(packetPts.count());
      if (collectPerformanceStats &&
          g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
        g_Instance->m_AudioBytesOutput.fetch_add(
          static_cast<uint64_t>(encodedPacket.size()), std::memory_order_relaxed);
      }
      s_pktPts += encodedFrameDuration;
      s_estimatedAudioEnd = std::max(s_estimatedAudioEnd, ntp) + encodedFrameDuration;
      avprobe::RecordQueue((s_estimatedAudioEnd - ntp).count());
      s_OpusDolbyTranscodeErrors = 0;
    }
    return;
  }

  // Check if the Web Audio backend is rendering this streaming session
  if (s_AudioBackend == AudioBackend::WebAudio) {
    // Decode the audio packet and schedule it for playback on the main thread
    DecodeAndScheduleFrame(g_Instance->m_OpusDecoder,
      reinterpret_cast<unsigned char*>(sampleData), sampleLength
    );
    return;
  }

  // Check if audio playback has not started
  if (!g_Instance->m_AudioStarted) {
    return;
  }

  // Check if this is the first audio frame
  if (!s_hasFirstFrame) {
    // Record the time of the first frame
    s_firstAppend = std::chrono::steady_clock::now();
    // Update the flag to indicate that the first frame has been processed
    s_hasFirstFrame = true;
  }

  // Get the current time and calculate the time elapsed since the first frame
  auto now = std::chrono::steady_clock::now();
  TimeStamp ntp = now - s_firstAppend;

  // Check if audio synchronization is enabled and if packet dropping is necessary to avoid overflow
  if (s_AudioSyncEnabled && ntp + kAudioBufferMargin < s_estimatedAudioEnd) {
    ClLogMessage("Dropping audio packet to avoid overflow: PTS=%.03f NTP=%.03f\n", s_pktPts.count(), ntp.count());
    avprobe::CountDrop();
    return;
  }

  // Submit compressed Opus directly when EMSS accepted the experimental Opus track.
  if (g_Instance->m_OpusPassthrough.load()) {
    AppendOpusPassthroughPacket(&g_Instance->m_AudioTrack,
      g_Instance->m_AudioSessionId.load(),
      reinterpret_cast<unsigned char*>(sampleData), sampleLength);
  } else {
    // Preserve the existing libopus-to-PCM path as the fallback.
    DecodeAndAppendPacket(&g_Instance->m_AudioTrack,
      g_Instance->m_AudioSessionId.load(), g_Instance->m_OpusDecoder,
      reinterpret_cast<unsigned char*>(sampleData), sampleLength
    );
  }

  // Update the estimated audio end time to prevent future overflow
  s_estimatedAudioEnd = std::max(s_estimatedAudioEnd, ntp) + s_frameDuration;
  avprobe::RecordQueue((s_estimatedAudioEnd - ntp).count());
}

// NOTE: The capabilities are updated before every connection in ConnectionThreadFunc, as the
// Web Audio backend also announces CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION. The value
// below is the one used by the EMSS backend, which is the default audio backend.
AUDIO_RENDERER_CALLBACKS MoonlightInstance::s_ArCallbacks = {
  .init = MoonlightInstance::AudDecInit,
  .cleanup = MoonlightInstance::AudDecCleanup,
  .decodeAndPlaySample = MoonlightInstance::AudDecDecodeAndPlaySample,
  .capabilities = CAPABILITY_DIRECT_SUBMIT,
};
