#include "moonlight_wasm.hpp"
#include "video_texture_renderer.hpp"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

#include <pairing.h>
#include <iostream>

extern char* g_UniqueId;
extern "C" int NegotiatedVideoFormat;

#include <emscripten.h>
#include <emscripten/html5.h>

#include "samsung/wasm/emss_version_info.h"

#include <openssl/evp.h>
#include <openssl/rand.h>

#include <netinet/in.h>
#include <sys/socket.h>
#include <arpa/inet.h>

// Requests the Wasm module to connect to the specified server
#define MSG_START_REQUEST "startRequest"
// Requests the Wasm module to stop streaming
#define MSG_STOP_REQUEST "stopRequest"
// Sent by the Wasm module when streaming has stopped, whether requested by the user or not
#define MSG_STREAM_TERMINATED "streamTerminated: "
// Requests the Wasm module to open the specified URL
#define MSG_OPENURL "openUrl"

using EmssLatencyMode = samsung::wasm::ElementaryMediaStreamSource::LatencyMode;
using EmssRenderingMode = samsung::wasm::ElementaryMediaStreamSource::RenderingMode;

MoonlightInstance* g_Instance;

MoonlightInstance::MoonlightInstance()
  : m_AudioBackend(AudioBackend::Emss),
    m_AudioJitterMs(0),
    m_OpusDecoder(NULL),
    m_MouseLocked(false),
    m_MouseLastPosX(-1),
    m_MouseLastPosY(-1),
    m_WaitingForAllModifiersUp(false),
    m_AccumulatedTicks(0),
    m_MouseDeltaX(0),
    m_MouseDeltaY(0),
    m_HttpThreadPoolSequence(0),
    m_Dispatcher("Curl"),
    m_Mutex(),
    m_EmssStateChanged(),
    m_EmssAudioStateChanged(),
    m_EmssVideoStateChanged(),
    m_EmssReadyState(EmssReadyState::kDetached),
    m_AudioStarted(false),
    m_VideoStarted(false),
    m_AudioSessionId(0),
    m_VideoSessionId(0),
    m_MediaElementListener(this),
    m_MediaElement("wasm_module"),
    m_Source(nullptr),
    m_SourceListener(this),
    m_AudioTrackListener(this),
    m_VideoTrackListener(this),
    m_AudioTrack(),
    m_VideoTrack(),
    m_ConnectionCancelled(false),
    m_StopThread(0),
    m_SourceClosed(false),
    m_SourceAttached(false) {
      m_MediaElement.SetListener(&m_MediaElementListener);
      m_Dispatcher.start();
    }

MoonlightInstance::~MoonlightInstance() {
  {
    std::lock_guard<std::mutex> workerLock(m_PerformanceStatsWorkerMutex);
    std::lock_guard<std::mutex> dispatchLock(m_PerformanceStatsDispatchMutex);
    std::lock_guard<std::mutex> stateLock(m_PerformanceStatsMutex);
    m_PerformanceStatsEnabled.store(false, std::memory_order_relaxed);
    m_PerformanceStatsGeneration.fetch_add(1, std::memory_order_relaxed);
    m_PerformanceStatsSnapshotPending = false;
  }
  DisableAndDrainPerformanceStatsCallbacks();
  LiSetPerformanceStatsEnabled(false);
  StopPerformanceStatsThread();
  m_Dispatcher.stop();
}

bool MoonlightInstance::StartPerformanceStatsThread() {
  std::lock_guard<std::mutex> lock(m_PerformanceStatsMutex);
  if (m_PerformanceStatsThreadStarted) {
    return true;
  }

  m_PerformanceStatsThreadStop = false;
  m_PerformanceStatsSnapshotPending = false;
  const int result = pthread_create(&m_PerformanceStatsThread, NULL,
    MoonlightInstance::PerformanceStatsThreadFunc, this);
  if (result != 0) {
    m_PerformanceStatsThread = 0;
    return false;
  }

  m_PerformanceStatsThreadStarted = true;
  return true;
}

void MoonlightInstance::StopPerformanceStatsThread() {
  pthread_t thread = 0;
  {
    std::lock_guard<std::mutex> lock(m_PerformanceStatsMutex);
    if (!m_PerformanceStatsThreadStarted) {
      m_PerformanceStatsSnapshotPending = false;
      m_PerformanceStatsThreadStop = false;
      return;
    }
    m_PerformanceStatsThreadStop = true;
    m_PerformanceStatsSnapshotPending = false;
    thread = m_PerformanceStatsThread;
    m_PerformanceStatsChanged.notify_all();
  }

  if (!pthread_equal(pthread_self(), thread)) {
    pthread_join(thread, NULL);
  }

  {
    std::lock_guard<std::mutex> lock(m_PerformanceStatsMutex);
    m_PerformanceStatsThreadStarted = false;
    m_PerformanceStatsThreadStop = false;
    m_PerformanceStatsSnapshotPending = false;
    m_PerformanceStatsThread = 0;
  }
}

void MoonlightInstance::SetDolbyAudioOptions(const std::string& channelLayout, const std::string& decodingMode) {
  m_DolbyChannelLayout = channelLayout == "Normal" ? "Normal" : "Back";
  m_DolbyDecodingMode = (decodingMode == "HardwareWithFallback" || decodingMode == "Software")
    ? decodingMode : "Hardware";
  PostToJs("Setting Dolby channel layout to: " + m_DolbyChannelLayout);
  PostToJs("Setting Dolby decoding mode to: " + m_DolbyDecodingMode);
}

void MoonlightInstance::OnConnectionStarted(uint32_t unused) {
  // RTSP negotiation has completed: report the actual selected profile to Ambilight.
  // A requested HDR mode is not sufficient by itself; the host must have selected
  // a negotiated 10-bit format as well.
  const bool negotiated10Bit = (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_10BIT) != 0;
  const bool hdrActive = m_HdrModeEnabled && negotiated10Bit;
  // Preserve the actual encoder CSC mode even if an HDR request fell back to
  // an 8-bit profile; that can still be SDR encoded with Rec.2020 primaries.
  const int colorSpace = m_StreamConfig.colorSpace;
  const bool fullRange = m_StreamConfig.colorRange == COLOR_RANGE_FULL;
  PostToJs(std::string("AmbilightProfile: ") +
    (hdrActive ? "1" : "0") + "|" + std::to_string(colorSpace) + "|" +
    (fullRange ? "1" : "0"));

  // Refine the saved estimate for the next session without changing this stream's bitrate.
  PostToJs(std::string("NegotiatedAudio: ") + GetNegotiatedAudioInfo());
  PostToJs(std::string("Connection Established"));
}

std::string MoonlightInstance::GetNegotiatedAudioInfo() const {
  if (m_AudioBackend == AudioBackend::Disabled) return "OFF|0|-1";
  const char* codec = LiIsEac3AudioNegotiated() ? "EAC3" :
    (LiIsAc3AudioNegotiated() ? "AC3" : "OPUS");
  return std::string(codec) + "|" +
    std::to_string(CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(m_AudioConfig)) + "|" +
    std::to_string(LiGetNegotiatedAudioQuality());
}

void MoonlightInstance::OnConnectionStopped(uint32_t error) {
  // Stop overlay-only collection before the connection teardown worker begins.
  {
    std::lock_guard<std::mutex> dispatchLock(m_PerformanceStatsDispatchMutex);
    std::lock_guard<std::mutex> stateLock(m_PerformanceStatsMutex);
    m_PerformanceStatsEnabled.store(false, std::memory_order_relaxed);
    m_PerformanceStatsGeneration.fetch_add(1, std::memory_order_relaxed);
    m_PerformanceStatsSnapshotPending = false;
  }
  DisableAndDrainPerformanceStatsCallbacks();
  LiSetPerformanceStatsEnabled(false);
  StopPerformanceStatsThread();

  // Not running anymore
  m_Running = false;
  m_MediaCanPlay.store(false, std::memory_order_release);
  m_VideoTextureStartRequested.store(false, std::memory_order_release);

  // Unlock the mouse
  UnlockMouse();

  // Stop pending WebGL frame callbacks before the EMSS track is torn down.
  if (m_VideoTextureRenderer) {
    m_VideoTextureRenderer->Stop();
  }

  // Spawn teardown thread to cleanup EMSS pipeline
  pthread_create(&m_StopThread, NULL, MoonlightInstance::StopThreadFunc, NULL);

  // Notify the JS code that the stream has ended
  PostToJs(std::string(MSG_STREAM_TERMINATED + std::to_string((int)error)));
}

void MoonlightInstance::StopConnection() {
  CancelPendingSetup();

  // We'll need to call the listener ourselves since our connection terminated
  // callback won't be invoked for a manually requested termination.
  OnConnectionStopped(0);
}

void* MoonlightInstance::StopThreadFunc(void* context) {
  // We must join the connection thread first, because LiStopConnection must
  // not be invoked during LiStartConnection.
  pthread_join(g_Instance->m_ConnectionThread, NULL);

  // Force raise all modifier keys to avoid leaving them down after disconnecting
  LiSendKeyboardEvent(0xA0, KEY_ACTION_UP, 0);
  LiSendKeyboardEvent(0xA1, KEY_ACTION_UP, 0);
  LiSendKeyboardEvent(0xA2, KEY_ACTION_UP, 0);
  LiSendKeyboardEvent(0xA3, KEY_ACTION_UP, 0);
  LiSendKeyboardEvent(0xA4, KEY_ACTION_UP, 0);
  LiSendKeyboardEvent(0xA5, KEY_ACTION_UP, 0);

  g_Instance->m_Running = false;

  // The input thread only starts after successful connection establishment.
  if (g_Instance->m_InputThread != 0) {
    pthread_join(g_Instance->m_InputThread, NULL);
    g_Instance->m_InputThread = 0;
  }

  LiStopConnection();
  g_Instance->CloseMediaSource();
  return NULL;
}

void MoonlightInstance::CancelPendingSetup() {
  // Set cancellation under the same mutex used by setup waits, so a wait that
  // is about to start cannot miss the wake-up notification.
  std::unique_lock<std::mutex> lock(m_Mutex);
  m_ConnectionCancelled = true;
  m_EmssStateChanged.notify_all();
  m_EmssAudioStateChanged.notify_all();
  m_EmssVideoStateChanged.notify_all();
}

void MoonlightInstance::CloseMediaSource() {
  m_MediaCanPlay.store(false, std::memory_order_release);
  m_VideoTextureStartRequested.store(false, std::memory_order_release);
  if (m_VideoTextureRenderer) {
    m_VideoTextureRenderer->Stop();
  }
  if (!m_Source) {
    return;
  }

  {
    std::unique_lock<std::mutex> lock(m_Mutex);
    m_SourceClosed = false;
  }

  m_Source->Close([](samsung::wasm::OperationResult err) {
    g_Instance->m_AudioTrack = samsung::wasm::ElementaryMediaTrack();
    g_Instance->m_VideoTrack = samsung::wasm::ElementaryMediaTrack();

    std::unique_lock<std::mutex> lock(g_Instance->m_Mutex);
    g_Instance->m_SourceClosed = true;
    g_Instance->m_SourceClosedCV.notify_all();
  });

  // Bound the wait: the next StartStream waits for teardown, so an unbounded wait
  // here could freeze the UI if the media source never reports that it closed.
  std::unique_lock<std::mutex> lock(m_Mutex);
  const bool sourceClosed = m_SourceClosedCV.wait_for(lock, std::chrono::seconds(5), [this] {
    return m_SourceClosed.load();
  });
  lock.unlock();

  if (!sourceClosed) {
    ClLogMessage("Timed out waiting for the media source to close; retaining it to avoid destroying an active source\n");
  } else {
    // Detach the closed source from the persistent HTML media element so Tizen
    // does not keep displaying its final decoded frame between streaming sessions.
    m_MediaElement.SetSrc(nullptr);

    // Close() only transitions the source to the closed state; it does not
    // release the C++ object. Destroy it after detaching it from the media element.
    m_Source.reset();
    ClLogMessage("EMSS source object destroyed successfully\n");
  }

  m_EmssReadyState = EmssReadyState::kDetached;
  m_AudioStarted = false;
  m_VideoStarted = false;
  m_AudioSessionId = 0;
  m_VideoSessionId = 0;
  m_SourceAttached = false;
}

void* MoonlightInstance::InputThreadFunc(void* context) {
  MoonlightInstance* me = (MoonlightInstance*)context;

  while (me->m_Running) {
    me->PollGamepads();
    me->ReportMouseMovement();

    // Poll every 5 ms
    usleep(5 * 1000);
  }

  return NULL;
}

void* MoonlightInstance::ConnectionThreadFunc(void* context) {
  MoonlightInstance* me = (MoonlightInstance*)context;
  int err;
  SERVER_INFORMATION serverInfo;

  // Post a status update before we begin
  PostToJs(std::string("Starting connection to ") + me->m_Host);

  // Populate the server information
  LiInitializeServerInformation(&serverInfo);
  serverInfo.address = me->m_Host.c_str();
  serverInfo.serverInfoAppVersion = me->m_AppVersion.c_str();
  serverInfo.serverInfoGfeVersion = me->m_GfeVersion.c_str();
  serverInfo.rtspSessionUrl = me->m_RtspUrl.c_str();

  // Initialize the server codec mode support with default value
  serverInfo.serverCodecModeSupport = 0;
  // Handle setting of server codec mode support values ​​based on the selected video format
  if (me->m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_H264) { // H.264
    // Apply the appropriate value for the H.264 server codec
    serverInfo.serverCodecModeSupport |= SCM_H264;
    PostToJs("Selecting the server code mode to: SCM_H264");
  }
  if (me->m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_H265) { // HEVC
    // Apply the appropriate value for the HEVC server codec
    serverInfo.serverCodecModeSupport |= SCM_HEVC;
    PostToJs("Selecting the server code mode to: SCM_HEVC");
  }
  if (me->m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_H265_MAIN10) { // HEVC Main10
    // Apply the appropriate value for the HEVC Main10 server codec
    serverInfo.serverCodecModeSupport |= SCM_HEVC_MAIN10;
    PostToJs("Selecting the server code mode to: SCM_HEVC_MAIN10");
  }
  if (me->m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_AV1_MAIN8) { // AV1
    // Apply the appropriate value for the AV1 server codec
    serverInfo.serverCodecModeSupport |= SCM_AV1_MAIN8;
    PostToJs("Selecting the server code mode to: SCM_AV1_MAIN8");
  }
  if (me->m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_AV1_MAIN10) { // AV1 Main10
    // Apply the appropriate value for the AV1 Main10 server codec
    serverInfo.serverCodecModeSupport |= SCM_AV1_MAIN10;
    PostToJs("Selecting the server code mode to: SCM_AV1_MAIN10");
  }
  // Handle fall back logic for server codec mode support
  if (serverInfo.serverCodecModeSupport == 0) { // Unset
    // Fallback to H.264 if no server codec was selected
    serverInfo.serverCodecModeSupport = SCM_H264;
    PostToJs("Selecting the fallback server code mode to: SCM_H264");
  }

  // Initialize the audio renderer capabilities with the value shared by both audio backends.
  // The learned preference is applied only to EMSS Opus sessions where Dolby passthrough
  // is not enabled; it must not affect Web Audio or native Dolby sessions.
  const bool requestSlowOpusDecoder =
    me->m_SlowOpusDecoderRequired.load(std::memory_order_relaxed) &&
    me->m_AudioBackend == AudioBackend::Emss &&
    !me->m_OpticalOutputEnabled;
  me->m_SlowOpusDecoderActive.store(requestSlowOpusDecoder, std::memory_order_relaxed);
  MoonlightInstance::s_ArCallbacks.capabilities = CAPABILITY_DIRECT_SUBMIT;
  if (me->m_SlowOpusDecoderActive.load(std::memory_order_relaxed)) {
    MoonlightInstance::s_ArCallbacks.capabilities |= CAPABILITY_SLOW_OPUS_DECODER;
    PostToJs("Requesting 10 ms Opus packets because this TV previously rejected hardware Opus passthrough");
  } else {
  }
  // Handle setting of the audio renderer capabilities based on the selected audio backend
  if (me->m_AudioBackend == AudioBackend::WebAudio) { // Web Audio
    // The Web Audio backend reads the samples per frame from the Opus configuration, so it can
    // render the longer frames that the RTSP negotiation may choose on low bitrate streams
    MoonlightInstance::s_ArCallbacks.capabilities |= CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION;
    PostToJs("Selecting the audio renderer capabilities to: CAPABILITY_DIRECT_SUBMIT | CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION");
  } else { // EMSS, or disabled audio output
    // EMSS can submit compressed AC-3/E-AC-3 packets directly to Tizen's native player.
    // Advertise support for any chosen layout; the negotiated codec determines the track.
    if (me->m_AudioBackend == AudioBackend::Emss && me->m_OpticalOutputEnabled) {
      MoonlightInstance::s_ArCallbacks.capabilities |= CAPABILITY_SUPPORTS_AC3_PASSTHROUGH;
      PostToJs("Advertising optional AC-3/E-AC-3 passthrough support via EMSS");
    }
    PostToJs("Selecting the audio renderer capabilities to: CAPABILITY_DIRECT_SUBMIT");
  }

  err = LiStartConnectionEx(&serverInfo, &me->m_StreamConfig, &MoonlightInstance::s_ClCallbacks,
    &MoonlightInstance::s_DrCallbacks, &MoonlightInstance::s_ArCallbacks, NULL, 0, NULL, 0,
    me->m_AudioBackend != AudioBackend::Disabled);
  if (err != 0) {
    {
      std::lock_guard<std::mutex> dispatchLock(me->m_PerformanceStatsDispatchMutex);
      std::lock_guard<std::mutex> stateLock(me->m_PerformanceStatsMutex);
      me->m_PerformanceStatsEnabled.store(false, std::memory_order_relaxed);
      me->m_PerformanceStatsGeneration.fetch_add(1, std::memory_order_relaxed);
      me->m_PerformanceStatsSnapshotPending = false;
    }
    me->DisableAndDrainPerformanceStatsCallbacks();
    LiSetPerformanceStatsEnabled(false);
    me->StopPerformanceStatsThread();

    // A failed media setup may leave the source attached. Clean it up before
    // telling JavaScript the stream ended, so the next session can start cleanly.
    if (!me->m_ConnectionCancelled && me->m_SourceAttached) {
      me->CloseMediaSource();
    }

    // Notify the JS code that the stream has ended!
    // NB: We pass error code 0 here to avoid triggering a "Connection terminated" warning message.
    if (me->m_ConnectionCancelled) {
      PostToJs(MSG_STREAM_TERMINATED + std::to_string(0));
    } else {
      PostToJs(MSG_STREAM_TERMINATED + std::to_string(err));
    }
    return NULL;
  }

  // Set running state before starting connection-specific threads
  me->m_Running = true;

  pthread_create(&me->m_InputThread, NULL, MoonlightInstance::InputThreadFunc, me);

  return NULL;
}

static void HexStringToBytes(const char* str, char* output) {
  for (size_t i = 0; i < strlen(str); i += 2) {
    sscanf(&str[i], "%2hhx", &output[i / 2]);
  }
}

MessageResult MoonlightInstance::StartStream(std::string host, int httpPort, std::string width, std::string height, std::string fps, std::string bitrate,
  std::string rikey, std::string rikeyid, std::string appversion, std::string gfeversion, std::string rtspurl, int serverCodecModeSupport,
  bool framePacing, bool optimizeGames, bool rumbleFeedback, bool mouseEmulation, bool flipABfaceButtons, bool flipXYfaceButtons,
  std::string audioBackend, std::string audioConfig, bool opticalOutputEnabled, bool audioSync, int audioJitterMs, bool playHostAudio, bool decryptHostAudio,
  std::string videoCodec, bool hdrMode, bool fullRange, bool gameMode, bool disableWarnings, bool performanceStats,
  std::string h264Level, bool selectHoldStreamMenu, std::string mouseEmulationStick, bool forceSoftwareOpus, bool forceVideoTexture) {
  
  DisableAndDrainPerformanceStatsCallbacks();
  {
    std::lock_guard<std::mutex> workerLock(m_PerformanceStatsWorkerMutex);
    std::lock_guard<std::mutex> dispatchLock(m_PerformanceStatsDispatchMutex);
    std::lock_guard<std::mutex> stateLock(m_PerformanceStatsMutex);
    m_PerformanceStatsEnabled.store(false, std::memory_order_relaxed);
    m_PerformanceStatsGeneration.fetch_add(1, std::memory_order_relaxed);
    m_PerformanceStatsSessionInfoSent.store(false, std::memory_order_relaxed);
    m_PerformanceStatsSnapshotPending = false;
  }
  StopPerformanceStatsThread();
  if (m_StopThread != 0) {
    pthread_join(m_StopThread, NULL);
    m_StopThread = 0;
  }
  LiSetPerformanceStatsEnabled(false);
  m_ConnectionCancelled = false;
  m_SourceClosed = false;

  // Read the learned TV-specific preference before starting the connection thread,
  // so the capability is present when Moonlight builds the RTSP/SDP negotiation.
  m_SlowOpusDecoderRequired.store(EM_ASM_INT({
    try {
      return localStorage.getItem('moonlight.slowOpusDecoderRequired') === 'true' ? 1 : 0;
    } catch (error) {
      return 0;
    }
  }) != 0, std::memory_order_relaxed);
  m_SlowOpusDecoderActive.store(false, std::memory_order_relaxed);
  m_SourceAttached = false;
  m_MediaCanPlay.store(false, std::memory_order_release);
  m_VideoTextureStartRequested.store(false, std::memory_order_release);
  m_InputThread = 0;

  // Reset Opus passthrough probing once per streaming session, independent of EMSS latency mode.
  m_OpusProbeAttempted.store(false);
  m_OpusTrackAddCompleted.store(false);
  m_OpusTrackAddSucceeded.store(false);
  m_OpusPassthrough.store(false);
  m_OpusHardwareActive.store(false);
  m_OpusToDolbyTranscode.store(false);
  m_OpusDolbyTranscodeLatencyMs.store(0.0, std::memory_order_relaxed);

  PostToJs("Setting the Host address to: " + host + ":" + std::to_string(httpPort));
  PostToJs("Setting the Video resolution to: " + width + "x" + height);
  PostToJs("Setting the Video frame rate to: " + fps + " FPS");
  PostToJs("Setting the Video bitrate to: " + bitrate + " Kbps");
  PostToJs("Setting the Remote input key to: " + rikey);
  PostToJs("Setting the Remote input key ID to: " + rikeyid);
  PostToJs("Setting the App version to: " + appversion);
  PostToJs("Setting the GFE version to: " + gfeversion);
  PostToJs("Setting the RTSP session URL to: " + rtspurl);
  PostToJs("Setting the Server codec mode support to: " + std::to_string(serverCodecModeSupport));
  PostToJs("Setting the Video frame pacing to: " + std::to_string(framePacing));
  PostToJs("Setting the Optimize game settings to: " + std::to_string(optimizeGames));
  PostToJs("Setting the Rumble feedback to: " + std::to_string(rumbleFeedback));
  PostToJs("Setting the Mouse emulation to: " + std::to_string(mouseEmulation));
  PostToJs("Setting the Flip A/B face buttons to: " + std::to_string(flipABfaceButtons));
  PostToJs("Setting the Flip X/Y face buttons to: " + std::to_string(flipXYfaceButtons));
  PostToJs("Setting the Audio backend to: " + audioBackend);
  PostToJs("Setting the Audio configuration to: " + audioConfig);
  PostToJs("Optical output enabled: " + std::to_string(opticalOutputEnabled));
  m_OpticalOutputEnabled = opticalOutputEnabled;
  m_ForceSoftwareOpus = forceSoftwareOpus && audioBackend == "EMSS";
  if (m_ForceSoftwareOpus) {
    ClLogMessage("Software Opus decoding forced by user preference; native Opus passthrough will be skipped\n");
  }
  PostToJs("Setting the Audio synchronization to: " + std::to_string(audioSync));
  PostToJs("Setting the Audio jitter buffer to: " + std::to_string(audioJitterMs) + " ms");
  PostToJs("Setting the Play host audio to: " + std::to_string(playHostAudio));
  PostToJs("Setting the Decrypt host audio to: " + std::to_string(decryptHostAudio));
  PostToJs("Setting the Video codec to: " + videoCodec);
  m_H264Level = h264Level.empty() ? "Auto" : h264Level;
  PostToJs("Setting the H.264 level override to: " + m_H264Level);
  PostToJs("Setting the Video HDR mode to: " + std::to_string(hdrMode));
  PostToJs("Setting the Full color range to: " + std::to_string(fullRange));
  PostToJs("Setting the Game mode to: " + std::to_string(gameMode));
  PostToJs("Setting the Disable connection warnings to: " + std::to_string(disableWarnings));
  PostToJs("Setting the Performance statistics to: " + std::to_string(performanceStats));

  // Populate the stream configuration
  LiInitializeStreamConfiguration(&m_StreamConfig);
  m_StreamConfig.width = stoi(width);
  m_StreamConfig.height = stoi(height);
  m_StreamConfig.fps = stoi(fps);
  m_StreamConfig.bitrate = stoi(bitrate); // kilobits per second
  m_StreamConfig.packetSize = 1392;
  m_StreamConfig.streamingRemotely = STREAM_CFG_AUTO;

  // Initialize the audio backend with default value
  m_AudioBackend = AudioBackend::Emss;
  // Handle setting of the audio backend based on the selected backend
  if (audioBackend == "EMSS") { // Elementary Media Stream Source
    // Apply the appropriate value for the EMSS backend
    m_AudioBackend = AudioBackend::Emss;
    PostToJs("Selecting the audio backend to: AUDIO_BACKEND_EMSS");
  } else if (audioBackend == "WebAudio") { // Web Audio
    // Apply the appropriate value for the Web Audio backend
    m_AudioBackend = AudioBackend::WebAudio;
    PostToJs("Selecting the audio backend to: AUDIO_BACKEND_WEB_AUDIO");
  } else if (audioBackend == "Disabled") { // No audio output
    // Apply the appropriate value when the audio output is disabled
    m_AudioBackend = AudioBackend::Disabled;
    PostToJs("Selecting the audio backend to: AUDIO_BACKEND_DISABLED");
  } else { // Unknown
    // Default case for unsupported audio backend selection
    ClLogMessage("Unsupported audio backend '%s' detected! Reverting to the default backend...\n", audioBackend.c_str());
    PostToJs("Selecting the fallback audio backend to: AUDIO_BACKEND_EMSS");
  }

  // Initialize the audio configuration with default value
  m_StreamConfig.audioConfiguration = 0;
  // Handle setting of audio configuration values ​​based on the selected audio
  if (audioConfig == "Stereo") { // Stereo
    // Apply the appropriate value for the Stereo audio
    m_StreamConfig.audioConfiguration |= AUDIO_CONFIGURATION_STEREO;
    PostToJs("Selecting the audio config to: AUDIO_CONFIGURATION_STEREO");
  } else if (audioConfig == "51Surround") { // 5.1 Surround
    // Apply the appropriate value for the 5.1 Surround audio
    m_StreamConfig.audioConfiguration |= AUDIO_CONFIGURATION_51_SURROUND;
    PostToJs("Selecting the audio config to: AUDIO_CONFIGURATION_51_SURROUND");
  } else if (audioConfig == "71Surround") { // 7.1 Surround
    // Apply the appropriate value for the 7.1 Surround audio
    m_StreamConfig.audioConfiguration |= AUDIO_CONFIGURATION_71_SURROUND;
    PostToJs("Selecting the audio config to: AUDIO_CONFIGURATION_71_SURROUND");
  } else { // Unknown
    // Default case for unsupported audio selection
    ClLogMessage("Unsupported audio config '%s' detected! Reverting to the default audio...\n", audioConfig.c_str());
  }
  // Handle fall back logic for audio configuration
  if (m_StreamConfig.audioConfiguration == 0) { // Unset
    // Fallback to Stereo if no audio was selected
    m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
    PostToJs("Selecting the fallback audio config to: AUDIO_CONFIGURATION_STEREO");
  }
  // Store the effective audio configuration value from the stream configuration.
  m_AudioConfig = m_StreamConfig.audioConfiguration;

  // Initialize the supported video format with default value
  m_StreamConfig.supportedVideoFormats = 0;
  // Handle setting of supported video format values ​​based on the selected codec
  if (videoCodec == "H264") { // H.264
    // Apply the appropriate value for the H.264 codec
    m_StreamConfig.supportedVideoFormats |= VIDEO_FORMAT_H264;
    PostToJs("Selecting the video format to: VIDEO_FORMAT_H264");
  } else if (videoCodec == "HEVC") { // HEVC
    // Apply the desired HDR or SDR profile ​for the HEVC codec based on the HDR toggle switch state
    m_StreamConfig.supportedVideoFormats |= hdrMode ? VIDEO_FORMAT_H265_MAIN10 : VIDEO_FORMAT_H265;
    PostToJs(hdrMode ? "Selecting the video format to: VIDEO_FORMAT_H265_MAIN10" : "Selecting the video format to: VIDEO_FORMAT_H265");
  } else if (videoCodec == "AV1") { // AV1
    // Apply the desired HDR or SDR profile ​for the AV1 codec based on the HDR toggle switch state
    m_StreamConfig.supportedVideoFormats |= hdrMode ? VIDEO_FORMAT_AV1_MAIN10 : VIDEO_FORMAT_AV1_MAIN8;
    PostToJs(hdrMode ? "Selecting the video format to: VIDEO_FORMAT_AV1_MAIN10" : "Selecting the video format to: VIDEO_FORMAT_AV1_MAIN8");
  } else { // Unknown
    // Default case for unsupported codec selection
    ClLogMessage("Unsupported video codec '%s' detected! Reverting to the default codec...\n", videoCodec.c_str());
  }
  // Handle fall back logic for supported video formats
  if (m_StreamConfig.supportedVideoFormats == 0) { // Unset
    // Fallback to H.264 if no codec was selected
    m_StreamConfig.supportedVideoFormats = VIDEO_FORMAT_H264;
    PostToJs("Selecting the fallback video format to: VIDEO_FORMAT_H264");
  }

  // Request the matching encoder colorimetry and range. SDR streams use Rec.709;
  // HDR streams use Rec.2020. The negotiated codec later determines whether HDR
  // actually became active for this session.
  m_StreamConfig.colorSpace =
    (hdrMode && (m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_MASK_10BIT) != 0)
      ? COLORSPACE_REC_2020 : COLORSPACE_REC_709;
  m_StreamConfig.colorRange = fullRange ? COLOR_RANGE_FULL : COLOR_RANGE_LIMITED;

  // Apply encryption audio only when decrypt host audio is enabled, otherwise disable encryption
  m_StreamConfig.encryptionFlags = decryptHostAudio ? ENCFLG_AUDIO : ENCFLG_NONE;

  // Load the rikey and rikeyid into the stream configuration
  HexStringToBytes(rikey.c_str(), m_StreamConfig.remoteInputAesKey);
  int rikeyiv = htonl(stoi(rikeyid));
  memcpy(m_StreamConfig.remoteInputAesIv, &rikeyiv, sizeof(rikeyiv));

  // Manage gamepad input states based on selected settings
  HandleGamepadInputState(rumbleFeedback, mouseEmulation, mouseEmulationStick == "left", selectHoldStreamMenu, flipABfaceButtons, flipXYfaceButtons);

  // Query capabilities only when the EMSS engine is actually starting.
  // Samsung exposes both the current and legacy EMSS implementations.
  m_UseVideoTexture = false;
  const auto emssVersionInfo = samsung::wasm::EmssVersionInfo::Create();
  const bool hasEmss = emssVersionInfo.has_emss || emssVersionInfo.has_legacy_emss;
  if (!hasEmss) {
    ClLogMessage("EMSS is not supported by this TV; refusing to create an ElementaryMediaStreamSource\n");
    PostToJs("EMSS is unavailable on this TV. Select the native WMP/ESPlusPlayer streaming engine.");
    return MessageResult::Reject(emscripten::val(std::string(
      "EMSS is not supported by this TV. Select the native WMP/ESPlusPlayer streaming engine."
    )));
  }

  // Samsung recommends MediaElement for game streaming. VideoTexture is
  // available only as an explicit experimental override for Low latency.
  // UltraLow always remains paired with MediaElement.
  const bool useUltraLowLatency = gameMode && emssVersionInfo.has_ultra_low_latency;
  const bool hasSafeLowVideoTexture =
    emssVersionInfo.has_video_texture &&
    emssVersionInfo.has_low_latency_video_texture;
  m_UseVideoTexture = forceVideoTexture && !useUltraLowLatency && hasSafeLowVideoTexture;

  const EmssLatencyMode selectedLatencyMode = useUltraLowLatency
    ? EmssLatencyMode::kUltraLow
    : EmssLatencyMode::kLow;
  PostToJs(useUltraLowLatency
    ? "Selecting the latency mode to: LATENCY_MODE_ULTRA_LOW"
    : "Selecting the latency mode to: LATENCY_MODE_LOW");

  // Both supported EMSS latency modes are considered game-optimized.
  const bool gameModeActive =
    selectedLatencyMode == EmssLatencyMode::kUltraLow ||
    selectedLatencyMode == EmssLatencyMode::kLow;
  PostToJs(std::string("GameModeStatus: ") + (gameModeActive ? "1" : "0"));

  if (forceVideoTexture && useUltraLowLatency) {
    ClLogMessage("Forced WebGL VideoTexture ignored because UltraLow requires MediaElement\\n");
    PostToJs("WebGL VideoTexture override is ignored in UltraLow mode; using MediaElement.");
  } else if (forceVideoTexture && !hasSafeLowVideoTexture) {
    ClLogMessage("Forced WebGL VideoTexture requested, but this TV does not support Low + VideoTexture; using MediaElement\\n");
    PostToJs("WebGL VideoTexture is not supported by this TV in Low latency mode. Using MediaElement.");
  }

  if (m_UseVideoTexture) {
    ClLogMessage("Experimental WebGL VideoTexture renderer explicitly requested; initializing surface\\n");
    if (!InitializeRenderingSurface(m_StreamConfig.width, m_StreamConfig.height)) {
      m_UseVideoTexture = false;
    }
  }

  const EmssRenderingMode selectedRenderingMode = m_UseVideoTexture
    ? EmssRenderingMode::kVideoTexture
    : EmssRenderingMode::kMediaElement;
  PostToJs(m_UseVideoTexture
    ? "Selecting the rendering mode to: RENDERING_MODE_VIDEO_TEXTURE"
    : "Selecting the rendering mode to: RENDERING_MODE_MEDIA_ELEMENT");

  m_Source = std::make_unique<samsung::wasm::ElementaryMediaStreamSource>(
    selectedLatencyMode,
    selectedRenderingMode
  );
  // Set the source listener to the media source
  m_Source->SetListener(&m_SourceListener);

  // Store the parameters from the start message
  m_Host = host;
  m_HttpPort = httpPort;
  m_AppVersion = appversion;
  m_GfeVersion = gfeversion;
  m_RtspUrl = rtspurl;
  m_ServerCodecModeSupport = serverCodecModeSupport;
  m_FramePacingEnabled = framePacing;
  m_OptimizeGamesEnabled = optimizeGames;
  m_RumbleFeedbackEnabled = rumbleFeedback;
  m_MouseEmulationEnabled = mouseEmulation;
  m_FlipABfaceButtonsEnabled = flipABfaceButtons;
  m_FlipXYfaceButtonsEnabled = flipXYfaceButtons;
  m_AudioSyncEnabled = audioSync;
  m_AudioJitterMs = audioJitterMs;
  m_PlayHostAudioEnabled = playHostAudio;
  m_DecryptHostAudioEnabled = decryptHostAudio;
  m_HdrModeEnabled = hdrMode;
  m_FullRangeEnabled = fullRange;
  m_GameModeEnabled = gameMode;
  m_DisableWarningsEnabled = disableWarnings;
  {
    std::lock_guard<std::mutex> dispatchLock(m_PerformanceStatsDispatchMutex);
    std::lock_guard<std::mutex> stateLock(m_PerformanceStatsMutex);
    m_PerformanceStatsGeneration.fetch_add(1, std::memory_order_relaxed);
    m_PerformanceStatsEnabled.store(false, std::memory_order_relaxed);
    m_PerformanceStatsSessionInfoSent.store(false, std::memory_order_relaxed);
    m_PerformanceStatsSnapshotPending = false;
  }
  // The saved preference is only a request for JavaScript to consider after
  // the startup transition disappears. No EMSS sampling or callbacks start here.
  m_PerformanceStatsCallbackState.store(0, std::memory_order_release);
  LiSetPerformanceStatsEnabled(false);
  PostToJs(std::string("StatsStateMsg: ") + (performanceStats ? "1" : "0"));

  // MediaElement requires no WebGL surface initialization. Start the connection now.
  pthread_create(&m_ConnectionThread, NULL, MoonlightInstance::ConnectionThreadFunc, this);

  return MessageResult::Resolve();
}

MessageResult MoonlightInstance::StopStream() {
  // Begin connection teardown
  StopConnection();

  return MessageResult::Resolve();
}

extern "C" void http_cancel_request();

MessageResult MoonlightInstance::CancelRequest() {
  ClLogMessage("%s: Canceling any ongoing HTTP request...\n", __func__);
  // Begin canceling the HTTP request
  http_cancel_request();

  return MessageResult::Resolve();
}

void MoonlightInstance::STUN_private(int callbackId) {
  unsigned int wanAddr;
  char addrStr[128] = {};

  if (LiFindExternalAddressIP4("stun.moonlight-stream.org", 3478, &wanAddr) == 0) {
    inet_ntop(AF_INET, &wanAddr, addrStr, sizeof(addrStr));
    PostPromiseMessage(callbackId, "resolve", std::string(addrStr, strlen(addrStr)));
  } else {
    PostPromiseMessage(callbackId, "resolve", "");
  }
}

void MoonlightInstance::STUN(int callbackId) {
  if (!m_Dispatcher.post_job(std::bind(&MoonlightInstance::STUN_private, this, callbackId), false)) {
    PostPromiseMessage(callbackId, "resolve", "");
  }
}

void MoonlightInstance::Pair_private(int callbackId, std::string serverMajorVersion, std::string address, int httpPort, std::string randomNumber) {
  char* ppkstr;
  int err = gs_pair(atoi(serverMajorVersion.c_str()), address.c_str(), (unsigned short)httpPort, randomNumber.c_str(), &ppkstr);

  ClLogMessage("Paired host address: %s:%d using PIN: %s with result: %d\n", address.c_str(), httpPort, randomNumber.c_str(), err);
  if (err == 0) {
    PostPromiseMessage(callbackId, "resolve", ppkstr);
    free(ppkstr);
  } else {
    PostPromiseMessage(callbackId, "reject", std::to_string(err));
  }
}

void MoonlightInstance::Pair(int callbackId, std::string serverMajorVersion, std::string address, int httpPort, std::string randomNumber) {
  ClLogMessage("%s with host address: %s:%d\n", __func__, address.c_str(), httpPort);
  if (!m_Dispatcher.post_job(std::bind(&MoonlightInstance::Pair_private, this, callbackId, serverMajorVersion, address, httpPort, randomNumber), false)) {
    PostPromiseMessage(callbackId, "reject", "Background worker queue is full");
  }
}

void MoonlightInstance::WakeOnLan(int callbackId, std::string macAddress) {
  if (!m_Dispatcher.post_job(std::bind(&MoonlightInstance::WakeOnLan_private, this, callbackId, macAddress), false)) {
    PostPromiseMessage(callbackId, "reject", "Background worker queue is full");
  }
}

void MoonlightInstance::WakeOnLan_private(int callbackId, std::string macAddress) {
  unsigned char magicPacket[102];
  unsigned char mac[6];

  // Validate and parse the MAC address
  if (sscanf(macAddress.c_str(), "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx", &mac[0], &mac[1], &mac[2], &mac[3], &mac[4], &mac[5]) != 6) {
    ClLogMessage("Invalid MAC address format: %s\n", macAddress.c_str());
    PostPromiseMessage(callbackId, "reject", "Invalid MAC address format");
    return;
  }

  // Check for invalid default MAC address (00:00:00:00:00:00)
  bool isZeroMac = true;
  for (int i = 0; i < 6; i++) {
    if (mac[i] != 0) {
      isZeroMac = false;
      break;
    }
  }
  if (isZeroMac) {
    ClLogMessage("Invalid MAC address: default zero MAC address not allowed: %s\n", macAddress.c_str());
    return;
  }

  // Fill magic packet with the MAC address
  for (int i = 0; i < 6; i++) {
    magicPacket[i] = 0xFF;
  }
  for (int i = 1; i <= 16; i++) {
    memcpy(&magicPacket[i * 6], &mac, 6 * sizeof(unsigned char));
  }

  // Create UDP socket
  int udpSocket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (udpSocket == -1) {
    ClLogMessage("Failed to create socket");
    PostPromiseMessage(callbackId, "reject", "Failed to create socket");
    return;
  }

  // Enable broadcasting
  int broadcast = 1;
  if (setsockopt(udpSocket, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast)) == -1) {
    ClLogMessage("Failed to enable broadcast");
    close(udpSocket);
    PostPromiseMessage(callbackId, "reject", "Failed to enable broadcast");
    return;
  }

  // Set up destination address for the magic packet
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = INADDR_BROADCAST;
  addr.sin_port = htons(9); // Wake-on-LAN typically uses port 9

  bool sent = false;

  // Send the magic packet over IPv4
  if (sendto(udpSocket, magicPacket, sizeof(magicPacket), 0, (struct sockaddr*) &addr, sizeof(addr)) == -1) {
    ClLogMessage("Failed to send magic packet to MAC address: %s\n", macAddress.c_str());
  } else {
    ClLogMessage("Magic packet sent successfully to MAC address: %s\n", macAddress.c_str());
    sent = true;
  }

  // Close the IPv4 socket
  close(udpSocket);

  // Send the magic packet over IPv6
  int udp6Socket = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
  if (udp6Socket != -1) {
    struct sockaddr_in6 addr6;
    memset(&addr6, 0, sizeof(addr6));
    addr6.sin6_family = AF_INET6;
    addr6.sin6_port = htons(9); // Wake-on-LAN typically uses port 9
    // ff02::1 is the link-local all-nodes multicast address
    inet_pton(AF_INET6, "ff02::1", &addr6.sin6_addr);

    if (sendto(udp6Socket, magicPacket, sizeof(magicPacket), 0, (struct sockaddr*) &addr6, sizeof(addr6)) == -1) {
      ClLogMessage("Failed to send IPv6 magic packet to MAC address: %s\n", macAddress.c_str());
    } else {
      ClLogMessage("IPv6 Magic packet sent successfully to MAC address: %s\n", macAddress.c_str());
      sent = true;
    }
    close(udp6Socket);
  }

  if (!sent) {
    PostPromiseMessage(callbackId, "reject", "Failed to send magic packet");
    return;
  }

  PostPromiseMessage(callbackId, "resolve", "Magic packet sent successfully to MAC address: " + macAddress);
}

bool MoonlightInstance::Init(uint32_t argc, const char* argn[], const char* argv[]) {
  g_Instance = this;
  return true;
}

int main(int argc, char** argv) {
  g_Instance = new MoonlightInstance();

  emscripten_set_keyup_callback(kCanvasName, NULL, EM_TRUE, handleKeyUp);
  emscripten_set_keydown_callback(kCanvasName, NULL, EM_TRUE, handleKeyDown);
  emscripten_set_mousedown_callback(kCanvasName, NULL, EM_TRUE, handleMouseDown);
  emscripten_set_mouseup_callback(kCanvasName, NULL, EM_TRUE, handleMouseUp);
  emscripten_set_mousemove_callback(kCanvasName, NULL, EM_TRUE, handleMouseMove);
  emscripten_set_wheel_callback(kCanvasName, NULL, EM_TRUE, handleWheel);

  // As we want to setup callbacks on DOM document and
  // emscripten_set_pointerlock... calls use document.querySelector
  // method, passing first argument to it, I've workaround for it
  // When passing address 0x1, js glue code replace it with document object
  static const char* kDocument = reinterpret_cast<const char*>(0x1);
  emscripten_set_pointerlockchange_callback(kDocument, NULL, EM_TRUE, handlePointerLockChange);
  emscripten_set_pointerlockerror_callback(kDocument, NULL, EM_TRUE, handlePointerLockError);
  EM_ASM(Module['noExitRuntime'] = true);
  unsigned char buffer[128];
  int rc = RAND_bytes(buffer, sizeof(buffer));

  if (rc != 1) {
    std::cout << "RAND_bytes failed\n";
  }
  RAND_seed(buffer, 128);
}

MessageResult startStream(std::string host, int httpPort, std::string width, std::string height, std::string fps, std::string bitrate,
  std::string rikey, std::string rikeyid, std::string appversion, std::string gfeversion, std::string rtspurl, int serverCodecModeSupport,
  bool framePacing, bool optimizeGames, bool rumbleFeedback, bool mouseEmulation, bool flipABfaceButtons, bool flipXYfaceButtons,
  std::string audioBackend, std::string audioConfig, bool opticalOutputEnabled, bool audioSync, int audioJitterMs, bool playHostAudio, bool decryptHostAudio,
  std::string videoCodec, bool hdrMode, bool fullRange, bool gameMode, bool disableWarnings, bool performanceStats,
  std::string h264Level, bool selectHoldStreamMenu, std::string mouseEmulationStick, bool forceSoftwareOpus, bool forceVideoTexture) {
  PostToJs("Starting the streaming session...");
  return g_Instance->StartStream(host, httpPort, width, height, fps, bitrate, rikey, rikeyid, appversion, gfeversion, rtspurl, serverCodecModeSupport,
  framePacing, optimizeGames, rumbleFeedback, mouseEmulation, flipABfaceButtons, flipXYfaceButtons, audioBackend, audioConfig, opticalOutputEnabled, audioSync,
  audioJitterMs, playHostAudio, decryptHostAudio, videoCodec, hdrMode, fullRange, gameMode, disableWarnings, performanceStats, h264Level, selectHoldStreamMenu, mouseEmulationStick, forceSoftwareOpus, forceVideoTexture);
}

void setDolbyAudioOptions(std::string dolbyChannelLayout, std::string dolbyDecodingMode) {
  if (!g_Instance) return;
  g_Instance->SetDolbyAudioOptions(dolbyChannelLayout, dolbyDecodingMode);
}

MessageResult stopStream() {
  PostToJs("Stopping the streaming session...");
  return g_Instance->StopStream();
}

MessageResult cancelRequest() {
  return g_Instance->CancelRequest();
}

void toggleStats() {
  g_Instance->TogglePerformanceStats();
}

bool hasDecodingModeSupport() {
  return samsung::wasm::EmssVersionInfo::Create().has_decoding_mode;
}

void stun(int callbackId) {
  g_Instance->STUN(callbackId);
}

void pair(int callbackId, std::string serverMajorVersion, std::string address, int httpPort, std::string randomNumber, std::string uniqueId) {
  if (g_UniqueId) {
    free(g_UniqueId);
  }
  g_UniqueId = strdup(uniqueId.c_str());
  g_Instance->Pair(callbackId, serverMajorVersion, address, httpPort, randomNumber);
}

void wakeOnLan(int callbackId, std::string macAddress) {
  g_Instance->WakeOnLan(callbackId, macAddress);
}

void PostToJs(std::string msg) {
  MAIN_THREAD_EM_ASM({
    const msg = UTF8ToString($0);
    window['handleMessage'](msg);
  }, msg.c_str());
}

void PostToJsAsync(std::string msg) {
  // MAIN_THREAD_ASYNC_EM_ASM queues execution on the browser main thread.
  // Its arguments are copied by value, not by pointee, so msg.c_str() would
  // become dangling as soon as this function returned. Keep an owned UTF-8
  // copy alive until the queued JavaScript callback consumes it.
  char* queuedMessage = static_cast<char*>(malloc(msg.size() + 1));
  if (queuedMessage == nullptr) {
    MoonlightInstance::ClLogMessage("Unable to allocate an asynchronous JavaScript message buffer\n");
    return;
  }
  memcpy(queuedMessage, msg.c_str(), msg.size() + 1);
  MAIN_THREAD_ASYNC_EM_ASM({
    const message = UTF8ToString($0);
    _free($0);
    window['handleMessage'](message);
  }, queuedMessage);
}

void PostPromiseMessage(int callbackId, const std::string& type, const std::string& response) {
  MAIN_THREAD_EM_ASM({
    const type = UTF8ToString($1);
    const response = UTF8ToString($2);
    window['handlePromiseMessage']($0, type, response);
  }, callbackId, type.c_str(), response.c_str());
}

void PostPromiseMessage(int callbackId, const std::string& type, const std::vector<uint8_t>& response) {
  MAIN_THREAD_EM_ASM({
    const type = UTF8ToString($1);
    const response = HEAPU8.slice($2, $2 + $3);
    window['handlePromiseMessage']($0, type, response);
  }, callbackId, type.c_str(), response.data(), response.size());
}

EMSCRIPTEN_BINDINGS(handle_message) {
  emscripten::value_object<MessageResult>("MessageResult").field("type", &MessageResult::type).field("ret", &MessageResult::ret);
  emscripten::function("startStream", &startStream);
  emscripten::function("setDolbyAudioOptions", &setDolbyAudioOptions);
  emscripten::function("resetEncryptionStatus", &LiResetEncryptionStatus);
  emscripten::function("getEncryptionStatus", &LiGetEncryptionStatus);
  emscripten::function("hasDecodingModeSupport", &hasDecodingModeSupport);
  emscripten::function("stopStream", &stopStream);
  emscripten::function("cancelRequest", &cancelRequest);
  emscripten::function("toggleStats", &toggleStats);
  emscripten::function("stun", &stun);
  emscripten::function("pair", &pair);
  emscripten::function("wakeOnLan", &wakeOnLan);
}
