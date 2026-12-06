#include "Limelight-internal.h"

#include <limits.h>

static int stage = STAGE_NONE;
static ConnListenerConnectionTerminated originalTerminationCallback;
static atomic_bool alreadyTerminated;
static PLT_THREAD terminationCallbackThread;
static atomic_int terminationCallbackErrorCode;
static atomic_bool gracefulTerminationReceived;

// Match ControlStream's one-second disconnect retransmission window.
#define TERMINATION_ERROR_GRACE_PERIOD_MS 1000

// Common globals
char* RemoteAddrString;
struct sockaddr_storage RemoteAddr;
struct sockaddr_storage LocalAddr;
SOCKADDR_LEN AddrLen;
int AppVersionQuad[4];
STREAM_CONFIGURATION StreamConfig;
CONNECTION_LISTENER_CALLBACKS ListenerCallbacks;
DECODER_RENDERER_CALLBACKS VideoCallbacks;
AUDIO_RENDERER_CALLBACKS AudioCallbacks;
bool AudioTransportEnabled = true;
bool AudioOutputEnabled = true;
int NegotiatedVideoFormat;
atomic_bool ConnectionInterrupted;
bool HighQualitySurroundSupported;
bool HighQualitySurroundEnabled;
bool DolbyAudioOffered;
bool HighQualityAudioEnabled;
OPUS_MULTISTREAM_CONFIGURATION NormalQualityOpusConfig;
OPUS_MULTISTREAM_CONFIGURATION HighQualityOpusConfig;
int AudioPacketDuration;
bool AudioEncryptionEnabled;
bool ReferenceFrameInvalidationSupported;
uint16_t RtspPortNumber;
uint16_t ControlPortNumber;
uint16_t AudioPortNumber;
uint16_t VideoPortNumber;
SS_PING AudioPingPayload;
SS_PING VideoPingPayload;
uint32_t ControlConnectData;
uint32_t SunshineFeatureFlags;
atomic_bool CaptureTimingSupported;
static atomic_bool CaptureTimingClockValid;
static atomic_uint_fast64_t CaptureTimingLastSampleTimeUs;
static atomic_uint_fast64_t CaptureTimingStateSequence;
static atomic_int_fast64_t CaptureTimingClockOffsetUs;
static atomic_uint_fast64_t CaptureTimingClockRttUs;

// Capture-timing snapshot writers are serialized by connection lifecycle or the ControlStream mutex.
static void beginCaptureTimingStateUpdate(void) {
    atomic_fetch_add_explicit(&CaptureTimingStateSequence, 1, memory_order_seq_cst);
}

static void endCaptureTimingStateUpdate(void) {
    atomic_fetch_add_explicit(&CaptureTimingStateSequence, 1, memory_order_seq_cst);
}

void LiSetCaptureTimingSupported(bool supported) {
    beginCaptureTimingStateUpdate();
    atomic_store_explicit(&CaptureTimingSupported, supported, memory_order_seq_cst);
    atomic_store_explicit(&CaptureTimingClockValid, false, memory_order_seq_cst);
    atomic_store_explicit(&CaptureTimingLastSampleTimeUs, 0, memory_order_seq_cst);
    atomic_store_explicit(&CaptureTimingClockOffsetUs, 0, memory_order_seq_cst);
    atomic_store_explicit(&CaptureTimingClockRttUs, 0, memory_order_seq_cst);
    endCaptureTimingStateUpdate();
}

void LiResetCaptureTimingSyncState(void) {
    beginCaptureTimingStateUpdate();
    atomic_store_explicit(&CaptureTimingClockValid, false, memory_order_seq_cst);
    atomic_store_explicit(&CaptureTimingLastSampleTimeUs, 0, memory_order_seq_cst);
    atomic_store_explicit(&CaptureTimingClockOffsetUs, 0, memory_order_seq_cst);
    atomic_store_explicit(&CaptureTimingClockRttUs, 0, memory_order_seq_cst);
    endCaptureTimingStateUpdate();
}

void LiUpdateCaptureTimingSyncState(bool valid, int64_t clockOffsetUs,
                                    uint64_t clockRttUs, uint64_t sampleTimeUs) {
    beginCaptureTimingStateUpdate();
    atomic_store_explicit(&CaptureTimingClockOffsetUs, valid ? clockOffsetUs : 0, memory_order_seq_cst);
    atomic_store_explicit(&CaptureTimingClockRttUs, valid ? clockRttUs : 0, memory_order_seq_cst);
    atomic_store_explicit(&CaptureTimingLastSampleTimeUs, valid ? sampleTimeUs : 0, memory_order_seq_cst);
    atomic_store_explicit(&CaptureTimingClockValid, valid, memory_order_seq_cst);
    endCaptureTimingStateUpdate();
}

bool LiGetCaptureTimingInfo(PCAPTURE_TIMING_INFO info) {
    uint64_t sequenceBefore;
    uint64_t sequenceAfter;
    uint64_t sampleTimeUs;
    uint64_t nowUs;
    bool supported;
    bool valid;
    int64_t clockOffsetUs;
    uint64_t clockRttUs;

    if (info == NULL) {
        return false;
    }

    for (;;) {
        sequenceBefore = atomic_load_explicit(&CaptureTimingStateSequence, memory_order_seq_cst);
        if (sequenceBefore & 1) {
            continue;
        }

        supported = atomic_load_explicit(&CaptureTimingSupported, memory_order_seq_cst);
        valid = atomic_load_explicit(&CaptureTimingClockValid, memory_order_seq_cst);
        clockOffsetUs = atomic_load_explicit(&CaptureTimingClockOffsetUs, memory_order_seq_cst);
        clockRttUs = atomic_load_explicit(&CaptureTimingClockRttUs, memory_order_seq_cst);
        sampleTimeUs = atomic_load_explicit(&CaptureTimingLastSampleTimeUs, memory_order_seq_cst);
        sequenceAfter = atomic_load_explicit(&CaptureTimingStateSequence, memory_order_seq_cst);
        if (sequenceBefore == sequenceAfter && !(sequenceAfter & 1)) {
            break;
        }
    }

    nowUs = sampleTimeUs != 0 ? PltGetMicroseconds() : 0;
    info->supported = supported;
    info->sampleAgeUs = (sampleTimeUs != 0 && nowUs >= sampleTimeUs) ? nowUs - sampleTimeUs : 0;
    info->synchronized = supported && valid && sampleTimeUs != 0 &&
                        nowUs >= sampleTimeUs && info->sampleAgeUs <= CAPTURE_TIMING_SYNC_VALIDITY_US;
    info->clockOffsetUs = info->synchronized ? clockOffsetUs : 0;
    info->clockRttUs = info->synchronized ? clockRttUs : 0;
    if (!supported) {
        info->sampleAgeUs = 0;
    }

    return supported;
}
uint32_t EncryptionFeaturesSupported;
uint32_t EncryptionFeaturesRequested;
uint32_t EncryptionFeaturesEnabled;
volatile int EncryptionStatus = -1;

void LiResetEncryptionStatus(void) {
    EncryptionStatus = -1;
}

int LiGetEncryptionStatus(void) {
    return EncryptionStatus;
}

// Connection stages
static const char* stageNames[STAGE_MAX] = {
    "none",
    "platform initialization",
    "name resolution",
    "audio stream initialization",
    "RTSP handshake",
    "control stream initialization",
    "video stream initialization",
    "input stream initialization",
    "control stream establishment",
    "video stream establishment",
    "audio stream establishment",
    "input stream establishment"
};

// Get the name of the current stage based on its number
const char* LiGetStageName(int stage) {
    return stageNames[stage];
}

// Interrupt a pending connection attempt. This interruption happens asynchronously
// so it is not safe to start another connection before LiStartConnection() returns.
void LiInterruptConnection(void) {
    // Signal anyone waiting on the global interrupted flag
    ConnectionInterrupted = true;
}

// Stop the connection by undoing the step at the current stage and those before it
void LiStopConnection(void) {
    // Disable termination callbacks now
    alreadyTerminated = true;

    // Set the interrupted flag
    LiInterruptConnection();

    if (stage == STAGE_INPUT_STREAM_START) {
        Limelog("Stopping input stream...");
        stopInputStream();
        stage--;
        Limelog("done\n");
    }
    if (stage == STAGE_AUDIO_STREAM_START) {
        Limelog("Stopping audio stream...");
        stopAudioStream();
        Limelog("done\n");
        stage--;
    }
    if (stage == STAGE_VIDEO_STREAM_START) {
        Limelog("Stopping video stream...");
        stopVideoStream();
        stage--;
        Limelog("done\n");
    }
    if (stage == STAGE_CONTROL_STREAM_START) {
        Limelog("Stopping control stream...");
        stopControlStream();
        stage--;
        Limelog("done\n");
    }
    if (stage == STAGE_INPUT_STREAM_INIT) {
        Limelog("Cleaning up input stream...");
        destroyInputStream();
        stage--;
        Limelog("done\n");
    }
    if (stage == STAGE_VIDEO_STREAM_INIT) {
        Limelog("Cleaning up video stream...");
        destroyVideoStream();
        stage--;
        Limelog("done\n");
    }
    if (stage == STAGE_CONTROL_STREAM_INIT) {
        Limelog("Cleaning up control stream...");
        destroyControlStream();
        stage--;
        Limelog("done\n");
    }
    if (stage == STAGE_RTSP_HANDSHAKE) {
        // Nothing to do
        stage--;
    }
    if (stage == STAGE_AUDIO_STREAM_INIT) {
        Limelog("Cleaning up audio stream...");
        destroyAudioStream();
        Limelog("done\n");
        stage--;
    }
    if (stage == STAGE_NAME_RESOLUTION) {
        // Nothing to do
        stage--;
    }
    if (stage == STAGE_PLATFORM_INIT) {
        Limelog("Cleaning up platform...");
        cleanupPlatform();
        stage--;
        Limelog("done\n");
    }
    LC_ASSERT(stage == STAGE_NONE);

    // The public snapshot must not report a negotiated session after teardown.
    LiSetCaptureTimingSupported(false);

    if (RemoteAddrString != NULL) {
        free(RemoteAddrString);
        RemoteAddrString = NULL;
    }
}

static void terminationCallbackThreadFunc(void* context)
{
    int errorCode = atomic_load_explicit(&terminationCallbackErrorCode, memory_order_acquire);

    // Media sockets may close before the reliable IDX_TERMINATION packet is
    // processed. Keep errors pending for the control stream's retransmission
    // window so an explicit graceful termination can take precedence.
    if (errorCode != 0) {
        PltSleepMs(TERMINATION_ERROR_GRACE_PERIOD_MS);
        if (atomic_load_explicit(&gracefulTerminationReceived, memory_order_acquire)) {
            errorCode = 0;
        }
    }

    originalTerminationCallback(errorCode);
}

// This shim callback runs the client's connectionTerminated() callback on a
// separate thread. This is neccessary because other internal threads directly
// invoke this callback. That can result in a deadlock if the client
// calls LiStopConnection() in the callback when the cleanup code
// attempts to join the thread that the termination callback (and LiStopConnection)
// is running on.
static void ClInternalConnectionTerminated(int errorCode)
{
    int err;
    int expectedErrorCode = INT_MIN;

    // If the connection is being stopped, no callback is needed
    if (ConnectionInterrupted) {
        return;
    }

    // Explicit graceful termination is authoritative, even if a media socket
    // error has already scheduled the termination callback.
    if (errorCode == 0) {
        atomic_store_explicit(&gracefulTerminationReceived, true, memory_order_release);
        atomic_store_explicit(&terminationCallbackErrorCode, 0, memory_order_release);
    }
    else if (!atomic_compare_exchange_strong_explicit(&terminationCallbackErrorCode,
                 &expectedErrorCode, errorCode, memory_order_acq_rel, memory_order_acquire)) {
        return;
    }

    // Only one thread may schedule the external callback. A later graceful
    // notification can still replace the pending error with success.
    if (atomic_exchange_explicit(&alreadyTerminated, true, memory_order_acq_rel)) {
        return;
    }

    // Invoke the termination callback on a separate thread
    err = PltCreateThread("AsyncTerm", terminationCallbackThreadFunc, NULL, &terminationCallbackThread);
    if (err != 0) {
        // Nothing we can safely do here, so we'll just assert on debug builds
        Limelog("Failed to create termination thread: %d\n", err);
        LC_ASSERT(err == 0);
    }

    // Detach the thread since we never wait on it
    PltDetachThread(&terminationCallbackThread);
}

static bool parseRtspPortNumberFromUrl(const char* rtspSessionUrl, uint16_t* port)
{
    // If the session URL is not present, we will just use the well known port
    if (rtspSessionUrl == NULL) {
        return false;
    }

    // Pick the last colon in the string to match the port number
    char* portNumberStart = strrchr(rtspSessionUrl, ':');
    if (portNumberStart == NULL) {
        return false;
    }

    // Skip the colon
    portNumberStart++;

    // Validate the port number
    long int rawPort = strtol(portNumberStart, NULL, 10);
    if (rawPort <= 0 || rawPort > 65535) {
        return false;
    }

    *port = (uint16_t)rawPort;
    return true;
}

// Starts the connection to the streaming machine
int LiStartConnectionEx(PSERVER_INFORMATION serverInfo, PSTREAM_CONFIGURATION streamConfig, PCONNECTION_LISTENER_CALLBACKS clCallbacks,
    PDECODER_RENDERER_CALLBACKS drCallbacks, PAUDIO_RENDERER_CALLBACKS arCallbacks, void* renderContext, int drFlags,
    void* audioContext, int arFlags, int audioOutputEnabled) {
    int err;

    AudioTransportEnabled = true;
    AudioOutputEnabled = audioOutputEnabled != 0;
    HighQualityAudioEnabled = false;

    // Do not expose a previous stream's encryption status while this connection negotiates.
    EncryptionStatus = -1;

    if (drCallbacks != NULL && (drCallbacks->capabilities & CAPABILITY_PULL_RENDERER) && drCallbacks->submitDecodeUnit) {
        Limelog("CAPABILITY_PULL_RENDERER cannot be set with a submitDecodeUnit callback\n");
        LC_ASSERT(false);
        err = -1;
        goto Cleanup;
    }

    if (drCallbacks != NULL && (drCallbacks->capabilities & CAPABILITY_PULL_RENDERER) && (drCallbacks->capabilities & CAPABILITY_DIRECT_SUBMIT)) {
        Limelog("CAPABILITY_PULL_RENDERER and CAPABILITY_DIRECT_SUBMIT cannot be set together\n");
        LC_ASSERT(false);
        err = -1;
        goto Cleanup;
    }

    if (serverInfo->serverCodecModeSupport == 0) {
        Limelog("serverCodecModeSupport field in SERVER_INFORMATION must be set!\n");
        LC_ASSERT(false);
        err = -1;
        goto Cleanup;
    }

    // Extract the appversion from the supplied string
    if (extractVersionQuadFromString(serverInfo->serverInfoAppVersion,
                                     AppVersionQuad) < 0) {
        Limelog("Invalid appversion string: %s\n", serverInfo->serverInfoAppVersion);
        err = -1;
        goto Cleanup;
    }

    // Replace missing callbacks with placeholders
    fixupMissingCallbacks(&drCallbacks, &arCallbacks, &clCallbacks);
    memcpy(&VideoCallbacks, drCallbacks, sizeof(VideoCallbacks));
    memcpy(&AudioCallbacks, arCallbacks, sizeof(AudioCallbacks));

#ifdef LC_DEBUG_RECORD_MODE
    // Install the pass-through recorder callbacks
    setRecorderCallbacks(&VideoCallbacks, &AudioCallbacks);
#endif

    // Hook the termination callback so we can avoid issuing a termination callback
    // after LiStopConnection() is called.
    //
    // Initialize ListenerCallbacks before anything that could call Limelog().
    originalTerminationCallback = clCallbacks->connectionTerminated;
    memcpy(&ListenerCallbacks, clCallbacks, sizeof(ListenerCallbacks));
    ListenerCallbacks.connectionTerminated = ClInternalConnectionTerminated;

    memset(&LocalAddr, 0, sizeof(LocalAddr));
    NegotiatedVideoFormat = 0;
    memcpy(&StreamConfig, streamConfig, sizeof(StreamConfig));
    RemoteAddrString = strdup(serverInfo->address);

    // The values in RTSP SETUP will be used to populate these.
    VideoPortNumber = 0;
    ControlPortNumber = 0;
    AudioPortNumber = 0;

    // Parse RTSP port number from RTSP session URL
    if (!parseRtspPortNumberFromUrl(serverInfo->rtspSessionUrl, &RtspPortNumber)) {
        // Use the well known port if parsing fails
        RtspPortNumber = 48010;

        Limelog("RTSP port: %u (RTSP URL parsing failed)\n", RtspPortNumber);
    }
    else {
        Limelog("RTSP port: %u\n", RtspPortNumber);
    }

    alreadyTerminated = false;
    atomic_store_explicit(&terminationCallbackErrorCode, INT_MIN, memory_order_release);
    atomic_store_explicit(&gracefulTerminationReceived, false, memory_order_release);
    ConnectionInterrupted = false;
    
    // Validate the audio configuration
    if (MAGIC_BYTE_FROM_AUDIO_CONFIG(StreamConfig.audioConfiguration) != 0xCA ||
            CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(StreamConfig.audioConfiguration) > AUDIO_CONFIGURATION_MAX_CHANNEL_COUNT) {
        Limelog("Invalid audio configuration specified\n");
        err = -1;
        goto Cleanup;
    }

    // FEC only works in 16 byte chunks, so we must round down
    // the given packet size to the nearest multiple of 16.
    StreamConfig.packetSize -= StreamConfig.packetSize % 16;

    if (StreamConfig.packetSize == 0) {
        Limelog("Invalid packet size specified\n");
        err = -1;
        goto Cleanup;
    }

    // Height must not be odd or NVENC will fail to initialize
    if (StreamConfig.height & 0x1) {
        Limelog("Encoder height must not be odd. Rounding %d to %d\n",
                StreamConfig.height,
                StreamConfig.height & ~0x1);
        StreamConfig.height = StreamConfig.height & ~0x1;
    }

    // Dimensions over 4096 are only supported with HEVC on NVENC
    if (!(StreamConfig.supportedVideoFormats & ~VIDEO_FORMAT_MASK_H264) &&
            (StreamConfig.width > 4096 || StreamConfig.height > 4096)) {
        Limelog("WARNING: Streaming at resolutions above 4K using H.264 will likely fail! Trying anyway!\n");
    }
    // Dimensions over 8192 aren't supported at all (even on Turing)
    else if (StreamConfig.width > 8192 || StreamConfig.height > 8192) {
        Limelog("WARNING: Streaming at resolutions above 8K will likely fail! Trying anyway!\n");
    }

    // Reference frame invalidation doesn't seem to work with resolutions much
    // higher than 1440p. I haven't figured out a pattern to indicate which
    // resolutions will work and which won't, but we can at least exclude
    // 4K from RFI to avoid significant persistent artifacts after frame loss.
    if (StreamConfig.width == 3840 && StreamConfig.height == 2160 &&
            (VideoCallbacks.capabilities & CAPABILITY_REFERENCE_FRAME_INVALIDATION_AVC) &&
            !IS_SUNSHINE()) {
        Limelog("Disabling reference frame invalidation for 4K streaming with GFE\n");
        VideoCallbacks.capabilities &= ~CAPABILITY_REFERENCE_FRAME_INVALIDATION_AVC;
    }
    
    Limelog("Initializing platform...");
    ListenerCallbacks.stageStarting(STAGE_PLATFORM_INIT);
    err = initializePlatform();
    if (err != 0) {
        Limelog("failed: %d\n", err);
        ListenerCallbacks.stageFailed(STAGE_PLATFORM_INIT, err);
        goto Cleanup;
    }
    stage++;
    LC_ASSERT(stage == STAGE_PLATFORM_INIT);
    ListenerCallbacks.stageComplete(STAGE_PLATFORM_INIT);
    Limelog("done\n");

    Limelog("Resolving host name...");
    ListenerCallbacks.stageStarting(STAGE_NAME_RESOLUTION);
    LC_ASSERT(RtspPortNumber != 0);
    if (RtspPortNumber != 48010) {
        // If we have an alternate RTSP port, use that as our test port. The host probably
        // isn't listening on 47989 or 47984 anyway, since they're using alternate ports.
        err = resolveHostName(serverInfo->address, AF_UNSPEC, RtspPortNumber, &RemoteAddr, &AddrLen);
        if (err != 0) {
            // Sleep for a second and try again. It's possible that we've attempt to connect
            // before the host has gotten around to listening on the RTSP port. Give it some
            // time before retrying.
            PltSleepMs(1000);
            err = resolveHostName(serverInfo->address, AF_UNSPEC, RtspPortNumber, &RemoteAddr, &AddrLen);
        }
    }
    else {
        // We use TCP 47984 and 47989 first here because we know those should always be listening
        // on hosts using the standard ports.
        //
        // TCP 48010 is a last resort because:
        // a) it's not always listening and there's a race between listen() on the host and our connect()
        // b) it's not used at all by certain host versions which perform RTSP over ENet
        err = resolveHostName(serverInfo->address, AF_UNSPEC, 47984, &RemoteAddr, &AddrLen);
        if (err != 0) {
            err = resolveHostName(serverInfo->address, AF_UNSPEC, 47989, &RemoteAddr, &AddrLen);
        }
        if (err != 0) {
            err = resolveHostName(serverInfo->address, AF_UNSPEC, 48010, &RemoteAddr, &AddrLen);
        }
    }
    if (err != 0) {
        Limelog("failed: %d\n", err);
        ListenerCallbacks.stageFailed(STAGE_NAME_RESOLUTION, err);
        goto Cleanup;
    }

    // Resolve LocalAddr by RemoteAddr.
    {
        SOCKADDR_LEN localAddrLen;
        err = getLocalAddressByUdpConnect(&RemoteAddr, AddrLen, RtspPortNumber, &LocalAddr, &localAddrLen);
        if (err != 0) {
            Limelog("failed to resolve local addr: %d\n", err);
            ListenerCallbacks.stageFailed(STAGE_NAME_RESOLUTION, err);
            goto Cleanup;
        }
        LC_ASSERT(localAddrLen == AddrLen);
    }

    stage++;
    LC_ASSERT(stage == STAGE_NAME_RESOLUTION);
    ListenerCallbacks.stageComplete(STAGE_NAME_RESOLUTION);
    Limelog("done\n");

    // If STREAM_CFG_AUTO was requested, determine the streamingRemotely value
    // now that we have resolved the target address and impose the video packet
    // size cap if required.
    if (StreamConfig.streamingRemotely == STREAM_CFG_AUTO) {
        bool isNat64 = isNat64SynthesizedAddress(&RemoteAddr);

        // It's possible to have a NAT64 prefix on a ULA or other private range,
        // so we must exclude NAT64 addresses from our local address checks.
        if (!isNat64 && isPrivateNetworkAddress(&RemoteAddr)) {
            StreamConfig.streamingRemotely = STREAM_CFG_LOCAL;
        }
        else {
            StreamConfig.streamingRemotely = STREAM_CFG_REMOTE;

            if (RemoteAddr.ss_family == AF_INET || isNat64) {
                // Cap packet size at 1024 for remote IPv4 streaming to avoid fragmentation.
                Limelog("Packet size capped at 1024 bytes for remote IPv4 streaming\n");
                StreamConfig.packetSize = 1024;
            }
            else {
                // IPv6 guarantees a minimum MTU of 1280 before fragmentation, so use a higher
                // packet size cap for remote IPv6 streaming (when not using NAT64 which isn't
                // end-to-end IPv6 traffic).
                Limelog("Packet size capped at 1184 bytes for remote IPv6 streaming\n");
                StreamConfig.packetSize = 1184;
            }
        }
    }

    Limelog("Initializing audio transport...");
    ListenerCallbacks.stageStarting(STAGE_AUDIO_STREAM_INIT);
    err = initializeAudioStream();
    if (err != 0) {
        Limelog("failed: %d\n", err);
        ListenerCallbacks.stageFailed(STAGE_AUDIO_STREAM_INIT, err);
        goto Cleanup;
    }
    stage++;
    LC_ASSERT(stage == STAGE_AUDIO_STREAM_INIT);
    ListenerCallbacks.stageComplete(STAGE_AUDIO_STREAM_INIT);
    Limelog("done\n");

    Limelog("Starting RTSP handshake...");
    ListenerCallbacks.stageStarting(STAGE_RTSP_HANDSHAKE);
    err = performRtspHandshake(serverInfo);
    if (err != 0) {
        Limelog("failed: %d\n", err);
        ListenerCallbacks.stageFailed(STAGE_RTSP_HANDSHAKE, err);
        goto Cleanup;
    }
    stage++;
    LC_ASSERT(stage == STAGE_RTSP_HANDSHAKE);
    ListenerCallbacks.stageComplete(STAGE_RTSP_HANDSHAKE);
    Limelog("done\n");

    Limelog("Initializing control stream...");
    ListenerCallbacks.stageStarting(STAGE_CONTROL_STREAM_INIT);
    err = initializeControlStream();
    if (err != 0) {
        Limelog("failed: %d\n", err);
        ListenerCallbacks.stageFailed(STAGE_CONTROL_STREAM_INIT, err);
        goto Cleanup;
    }
    stage++;
    LC_ASSERT(stage == STAGE_CONTROL_STREAM_INIT);
    ListenerCallbacks.stageComplete(STAGE_CONTROL_STREAM_INIT);
    Limelog("done\n");

    Limelog("Initializing video stream...");
    ListenerCallbacks.stageStarting(STAGE_VIDEO_STREAM_INIT);
    initializeVideoStream();
    stage++;
    LC_ASSERT(stage == STAGE_VIDEO_STREAM_INIT);
    ListenerCallbacks.stageComplete(STAGE_VIDEO_STREAM_INIT);
    Limelog("done\n");

    Limelog("Initializing input stream...");
    ListenerCallbacks.stageStarting(STAGE_INPUT_STREAM_INIT);
    initializeInputStream();
    stage++;
    LC_ASSERT(stage == STAGE_INPUT_STREAM_INIT);
    ListenerCallbacks.stageComplete(STAGE_INPUT_STREAM_INIT);
    Limelog("done\n");

    Limelog("Starting control stream...");
    ListenerCallbacks.stageStarting(STAGE_CONTROL_STREAM_START);
    err = startControlStream();
    if (err != 0) {
        Limelog("failed: %d\n", err);
        ListenerCallbacks.stageFailed(STAGE_CONTROL_STREAM_START, err);
        goto Cleanup;
    }
    stage++;
    LC_ASSERT(stage == STAGE_CONTROL_STREAM_START);
    ListenerCallbacks.stageComplete(STAGE_CONTROL_STREAM_START);
    Limelog("done\n");

    Limelog("Starting video stream...");
    ListenerCallbacks.stageStarting(STAGE_VIDEO_STREAM_START);
    err = startVideoStream(renderContext, drFlags);
    if (err != 0) {
        Limelog("Video stream start failed: %d\n", err);
        ListenerCallbacks.stageFailed(STAGE_VIDEO_STREAM_START, err);
        goto Cleanup;
    }
    stage++;
    LC_ASSERT(stage == STAGE_VIDEO_STREAM_START);
    ListenerCallbacks.stageComplete(STAGE_VIDEO_STREAM_START);
    Limelog("done\n");

    Limelog(AudioOutputEnabled ? "Starting audio playback..." : "Starting audio transport (playback disabled)...");
    ListenerCallbacks.stageStarting(STAGE_AUDIO_STREAM_START);
    err = startAudioStream(audioContext, arFlags);
    if (err != 0) {
        Limelog("Audio stream start failed: %d\n", err);
        ListenerCallbacks.stageFailed(STAGE_AUDIO_STREAM_START, err);
        goto Cleanup;
    }
    stage++;
    LC_ASSERT(stage == STAGE_AUDIO_STREAM_START);
    ListenerCallbacks.stageComplete(STAGE_AUDIO_STREAM_START);
    Limelog("done\n");

    Limelog("Starting input stream...");
    ListenerCallbacks.stageStarting(STAGE_INPUT_STREAM_START);
    err = startInputStream();
    if (err != 0) {
        Limelog("Input stream start failed: %d\n", err);
        ListenerCallbacks.stageFailed(STAGE_INPUT_STREAM_START, err);
        goto Cleanup;
    }
    stage++;
    LC_ASSERT(stage == STAGE_INPUT_STREAM_START);
    ListenerCallbacks.stageComplete(STAGE_INPUT_STREAM_START);
    Limelog("done\n");
    
    // Wiggle the mouse a bit to wake the display up
    LiSendMouseMoveEvent(1, 1);
    PltSleepMs(10);
    LiSendMouseMoveEvent(-1, -1);
    PltSleepMs(10);

    ListenerCallbacks.connectionStarted();

Cleanup:
    if (err != 0) {
        // Undo any work we've done here before failing
        LiStopConnection();
    }
    return err;
}

int LiStartConnection(PSERVER_INFORMATION serverInfo, PSTREAM_CONFIGURATION streamConfig, PCONNECTION_LISTENER_CALLBACKS clCallbacks,
    PDECODER_RENDERER_CALLBACKS drCallbacks, PAUDIO_RENDERER_CALLBACKS arCallbacks, void* renderContext, int drFlags,
    void* audioContext, int arFlags) {
    return LiStartConnectionEx(serverInfo, streamConfig, clCallbacks, drCallbacks, arCallbacks,
                              renderContext, drFlags, audioContext, arFlags, 1);
}

const char* LiGetLaunchUrlQueryParameters(void) {
    // v0 = Video encryption and control stream encryption v2
    // v1 = RTSP encryption
    return "&corever=1";
}
