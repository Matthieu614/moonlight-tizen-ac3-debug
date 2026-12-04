/* eslint-disable */

function normalizeStreamingEngine(value) {
  return value === 'ESPLUSPLAYER' || value === 'WMP' ? 'ESPLUSPLAYER' : value === 'EMSS' ? 'EMSS' : null;
}

// Explicit engine lifecycle state; native video readiness is independent of HTML video.
window._streamingEngineState = window._streamingEngineState || {
  selected: null, active: null, confirmed: false, videoReady: false
};
window.getStreamingEngineState = function() { return window._streamingEngineState; };
window.isNativeStreamingEngineActive = function() {
  var state = window._streamingEngineState;
  return !!state && state.active === 'ESPLUSPLAYER' && state.confirmed === true;
};
function resetStreamingEngineState(engine) {
  var normalized = normalizeStreamingEngine(engine);
  window._streamingEngineState = {
    selected: normalized, active: normalized, confirmed: false, videoReady: false
  };
  // Keep the legacy diagnostics fields synchronized until their remaining consumers migrate.
  window._activeStreamingEngine = normalized;
  window._activeStreamingEngineConfirmed = false;
}
function confirmStreamingEngineConnection() {
  var state = window._streamingEngineState;
  if (state && state.active) {
    state.confirmed = true;
    window._activeStreamingEngineConfirmed = true;
  }
}
function markStreamingEngineVideoReady() {
  var state = window._streamingEngineState;
  if (state && state.active && state.confirmed) state.videoReady = true;
}

function getSelectedStreamingEngine(args) {
  // Protocol callers pass args[35]. Startup/cleanup helpers without protocol
  // arguments resolve the same effective engine from the current launch snapshot,
  // then the direct-launch snapshot or last confirmed active session.
  if (args && args.length > 35 && args[35] != null) {
    return normalizeStreamingEngine(args[35]);
  }

  var snapshot = window._streamStartupSettingsSnapshot ||
    window._directSmartHubStreamSettings ||
    window.configSummarySnapshot;
  var persistedEngine = snapshot && (
    snapshot.streamingEngine ||
    (snapshot.preferences && snapshot.preferences.streamingEngine)
  );
  if (persistedEngine != null) return normalizeStreamingEngine(persistedEngine);

  var activeEngine = window._activeStreamingEngine;
  return activeEngine === 'ESPLUSPLAYER' ? 'ESPLUSPLAYER' : 'EMSS';
}

function startESPlusPlayerSession(args) {
  window._esplusStartupAudioHandoverRequested = false;
  if (!window.ESPlusPlayerTransport || typeof window.ESPlusPlayerTransport.startStream !== 'function') {
    pendingStreamApiMessage = 'ESPlusPlayer native transport is unavailable.';
    handleMessage('streamTerminated: -1');
    return;
  }

  var parameters = {
    host: args[0],
    w: args[2],
    h: args[3],
    fps: args[4],
    bitrate: args[5],
    rikey: args[6],
    rikeyid: args[7],
    appVer: args[8],
    gfeVer: args[9],
    rtspUrl: args[10],
    codecMode: args[11],
    // args[12] comes from streamSettings.framePacing in the persisted snapshot.
    framePacing: args[12] === true || args[12] === 1 || args[12] === 'true',
    debugMode: typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE === true,
    audioEnabled: (args[18] === 'ESPLUSPLAYER' || args[18] === 'WMP') && args[36] !== 'DISABLED',
    mouseEmulation: args[15] === true || args[15] === 1 || args[15] === 'true',
    mouseEmulationStick: args[34] === 'left' ? 'left' : 'right',
    selectHoldStreamMenu: args[33] === true || args[33] === 1 || args[33] === 'true',
    audioConfig: args[19],
    opticalOutputEnabled: !!args[20],
    audioPlaybackMode: args[36] || 'WMP_DIRECT',
    audioSyncEnabled: args[21] === true || args[21] === 1 || args[21] === 'true',
    videoCodec: args[25],
    hdr: args[26],
    fullRange: args[27],
    gameMode: !!args[28],
    disableWarnings: args[29] === true || args[29] === 1 || args[29] === 'true',
    performanceStats: Number(args[30]) !== 0
  };

  if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) {
    var diagnosticParameters = {};
    Object.keys(parameters).forEach(function(name) {
      // Keep the debug log useful without exposing addresses or session secrets.
      diagnosticParameters[name] = name === 'host' || name === 'rikey' || name === 'rtspUrl'
        ? '<redacted>'
        : parameters[name];
    });
    console.debug('[esplusplayer] Moonlight is requesting native stream startup', {
      parameters: diagnosticParameters
    });
  }

  var startupStatus = document.getElementById('loadingSpinnerMessage');
  if (startupStatus) startupStatus.textContent = t('Starting native video playback service...');

  window.ESPlusPlayerTransport.startStream(parameters).catch(function(error) {
    pendingStreamApiMessage = error && error.message
      ? error.message
      : String(error);
    if (error && error.code !== undefined) {
      pendingStreamApiMessage += ' (code ' + error.code + ')';
    }
    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) {
      console.debug('[esplusplayer] Native stream startup request failed', {
        name: error && error.name || null,
        message: pendingStreamApiMessage,
        code: error && error.code !== undefined ? error.code : null,
        nativePayload: error && error.nativePayload || null
      });
    }
    handleMessage('streamTerminated: -1');
  });
}

const SyncFunctions = {
  // no parameters
  'makeCert': (...args) => Module.makeCert(...args),
  // cert, privateKey, myUniqueid
  'httpInit': (...args) => Module.httpInit(...args),
  /* host, httpPort, width, height, fps, bitrate, rikey, rikeyid, appversion, gfeversion, rtspurl, serverCodecModeSupport,
  framePacing, optimizeGames, rumbleFeedback, mouseEmulation, flipABfaceButtons, flipXYfaceButtons, audioBackend,
  audioConfig, opticalOutputEnabled, audioSync, audioJitter, playHostAudio, decryptHostAudio, videoCodec, hdrMode,
  fullRange, gameMode, disableWarnings, performanceStats, dolbyChannelLayout, h264Level,
  selectHoldStreamMenu, mouseEmulationStick, persistedStreamingEngine, audioPlaybackMode, forceVideoTexture */
  'startRequest': (...args) => {
    // Reset overlay state for every new session, including sessions started after
    // a previous stream set performanceStatsStreamTerminated.
    beginPerformanceStatsStream();

    // Use only the explicitly selected engine. An unknown/unavailable preference
    // must fail closed; it must never be interpreted as permission to use EMSS.
    const activeStreamingEngine = getSelectedStreamingEngine(args);
    window._ambilightStreamStartRequested = false;
    window._ambilightStartedForCurrentStream = false;
    window._ambilightStartPromise = null;
    window._streamConnectionEstablished = false;
    window._ambilightColorProfile = null;
    window._ambilightRequestedFullRange = args[27] === true || args[27] === 1 || args[27] === 'true';
    window._confirmedGameMode = false;
    resetStreamingEngineState(activeStreamingEngine);
    performanceStatsSlowOpusStatusReady = activeStreamingEngine === 'ESPLUSPLAYER';
    window._negotiatedAudioInfo = null;
    window._esplusActiveAudioCodec = null;
    window._esplusActiveAudioInputCodec = null;
    window._esplusAudioQuality = null;
    if (!activeStreamingEngine) {
      pendingStreamApiMessage = 'Could not determine the selected streaming engine. Select EMSS or ESPlusPlayer and try again.';
      handleMessage('streamTerminated: -1');
      return {type: 'resolve', ret: null};
    }
    if (activeStreamingEngine === 'ESPLUSPLAYER') {
      startESPlusPlayerSession(args);
      return {type: 'resolve', ret: null};
    }
    const dolbyChannelLayout = args[31] || 'Back';
    const rawH264Level = args[32];
    const h264Level = rawH264Level == null || rawH264Level === ''
      ? 'Auto'
      : String(rawH264Level).replace(/\./g, '_');
    const selectHoldStreamMenu = !!args[33];
    const mouseEmulationStick = args[34] === 'left' ? 'left' : 'right';
    const audioPlaybackMode = typeof args[36] === 'string' ? args[36] : 'EMSS_OPUS_HARDWARE';
    const forceVideoTexture = args[37] === true || args[37] === 1 || args[37] === 'true';
    if (typeof Module.setDolbyChannelLayout === 'function') {
      Module.setDolbyChannelLayout(dolbyChannelLayout);
    }
    return Module.startStream(...args.slice(0, 31), h264Level, selectHoldStreamMenu, mouseEmulationStick, audioPlaybackMode, forceVideoTexture);
  },
  // no parameters
  'stopRequest': (...args) => {
    // Begin the same UI termination path for both engines before sending the
    // engine-specific stop signal. Unsolicited terminations converge on the same
    // helper from handleMessage('streamTerminated: ...') below.
    hidePerformanceStatsForStreamTermination();

    // Stop the engine captured when this session started, not a preference that
    // may have been changed while the stream was running.
    if (window._activeStreamingEngine === 'ESPLUSPLAYER') {
      if (window.ESPlusPlayerTransport && typeof window.ESPlusPlayerTransport.stopStream === 'function') {
        window.ESPlusPlayerTransport.stopStream().catch(function(error) {
          console.warn('[messages.js, stopRequest]', 'ESPlusPlayer stop request failed:', error);
        });
      } else {
        console.error('[messages.js, stopRequest] ESPlusPlayer was active but its transport is unavailable.');
      }
      return {type: 'resolve', ret: null};
    }
    return Module.stopStream(...args);
  },
  // no parameters
  'cancelRequest': (...args) => Module.cancelRequest(...args),
  // no parameters
  'toggleStats': (...args) => {
    togglePerformanceStatsOverlay();
    return {type: 'resolve', ret: null};
  },
};

const AsyncFunctions = {
  // url, ppk, binaryResponse
  'openUrl': (id, url, ppk, binary) => Module.openUrl(id, url, ppk, binary),
  // no parameters
  'STUN': (...args) => Module.stun(...args),
  // serverMajorVersion, address, httpPort, randomNumber
  'pair': (...args) => Module.pair(...args),
  // macAddress
  'wakeOnLan': (...args) => Module.wakeOnLan(...args),
};

var callbacks = {}
var callbacks_ids = 1;

function escapeHTML(value) {
  return String(value)
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;')
    .replace(/'/g, '&#39;');
}

function normalizeBackendMessageText(text) {
  return String(text || '')
    .replace(/\\n/g, '\n')
    .replace(/\r\n/g, '\n')
    .trim();
}

function replaceKnownStageLabels(text) {
  const stageLabels = [
    'none',
    'platform initialization',
    'name resolution',
    'audio stream initialization',
    'RTSP handshake',
    'control stream initialization',
    'video stream initialization',
    'input stream initialization',
    'control stream establishment',
    'video stream establishment',
    'audio stream establishment',
    'input stream establishment',
  ];

  const translatedStageLabels = [
    t('none'),
    t('platform initialization'),
    t('name resolution'),
    t('audio stream initialization'),
    t('RTSP handshake'),
    t('control stream initialization'),
    t('video stream initialization'),
    t('input stream initialization'),
    t('control stream establishment'),
    t('video stream establishment'),
    t('audio stream establishment'),
    t('input stream establishment'),
  ];

  let translated = text.replace(/\bStarting\b/g, t('Starting'));
  stageLabels.forEach((label, i) => {
    const escapedLabel = label.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
    translated = translated.replace(new RegExp(escapedLabel, 'gi'), translatedStageLabels[i]);
  });

  return translated;
}

function replaceKnownStatsLabels(text) {
  return text
    .replace(/Video stream:/g, t('Video stream:'))
    .replace(/Audio stream:/g, t('Audio stream:'))
    .replace(/Audio input:/g, t('Audio input:'))
    .replace(/Audio latency:/g, t('Audio latency:'))
    .replace(/Audio delay:/g, t('Audio delay:'))
    .replace(/Audio transcoding latency:/g, t('Audio delay:'))
    .replace(/Decoding mode: (Automatic|Hardware|Software)/g, function(match, mode) {
      return t('Decoding mode:') + ' ' + (mode === 'Automatic' ? t('Automatic') : mode);
    })
    .replace(/Audio FEC: (\d+) recovered · (\d+) failed · (\d+) out-of-order/g, function(match, recovered, failed, outOfOrder) {
      return t('Audio FEC:') + ' ' + recovered + ' ' + t(Number(recovered) === 1 ? 'FEC recovered (singular)' : 'FEC recovered') +
        ' · ' + failed + ' ' + t(Number(failed) === 1 ? 'FEC failed (singular)' : 'FEC failed') +
        ' · ' + outOfOrder + ' ' + t('FEC out-of-order');
    })
    .replace(/Codec:/g, t('Codec:'))
    .replace(/Frame rates:/g, t('Frame rates:'))
    .replace(/\\bRecv\\b/g, t('Recv'))
    .replace(/\\bDec\\b/g, t('Dec'))
    .replace(/\\bAccepted\\b/g, t('Accepted'))
    .replace(/Incoming bitrate from network:/g, t('Incoming bitrate from network:'))
    .replace(/Frames missing from stream:/g, t('Frames missing from stream:'))
    .replace(/Average network latency:/g, t('Average network latency:'))
    .replace(/\bvariance:/g, t('variance:'))
    .replace(/\bN\/A\b/g, t('N/A'))
    .replace(/Average decoding time:/g, t('Average decoding time:'))
    .replace(/Average processing time:/g, t('Average processing time:'))
    .replace(/Average frame queue delay:/g, t('Average frame queue delay:'))
    .replace(/Average renderer submit time:/g, t('Average renderer submit time:'))
    .replace(/Slow connection to PC\.\nReduce your bitrate!/g, t('Slow connection to PC.\nReduce your bitrate!'));
}


// Ignore queued statistics messages after a stream has terminated.
var performanceStatsStreamTerminated = false;
// True when this session advertised CAPABILITY_SLOW_OPUS_DECODER to the host.
window._slowOpusDecoderActive = false;
var h264TrackRejectionClosingMessage = null;
var videoTrackNotSupportedClosingMessage = null;
var audioTrackNotSupportedClosingMessage = null;
var videoTrackAddApiMessage = null;
var audioTrackAddApiMessage = null;
var pendingStreamDialogMessage = null;
var pendingStreamApiMessage = null;
var pendingMediaPipelineErrorMessage = null;
var pendingMediaPipelineApiMessage = null;
var pendingVideoTrackCloseErrorMessage = null;
var pendingVideoTrackCloseApiMessage = null;
// Prevent delayed native progress/error callbacks from overwriting the closing transition.
var streamTerminationTransitionActive = false;
var pendingMediaPipelineStopRequested = false;

function formatESPlusPlayerStartupDiagnostic(message) {
  if (typeof message !== 'string' || !/^ML-ERROR\b/.test(message)) return message;

  // ML-ERROR is a debug record containing internal state. Expose only the
  // startup stage in the dialog, prefixed with its originating engine.
  var stageMatch = message.match(/\bstage=(.*?)(?=\s+[A-Za-z][A-Za-z0-9_-]*=|$)/);
  if (stageMatch && stageMatch[1].trim()) {
    var stage = stageMatch[1].trim().replace(/[^A-Za-z0-9_.:/ -]/g, '').trim();
    if (stage) return 'ESPlusPlayer::' + stage;
  }

  return 'ESPlusPlayer::Stream startup';
}

function logStreamTerminationRecovery(stage, details) {
  if (typeof DEBUG_MODE === 'undefined' || !DEBUG_MODE) return;
  console.debug('[stream/recovery]', stage, details || '');
}

function stopStreamAfterMediaPipelineError() {
  if (pendingMediaPipelineStopRequested || !isInGame ||
      window._streamStartupFailureHandled || window._manualStreamStopRequested) return;
  pendingMediaPipelineStopRequested = true;
  try {
    Promise.resolve(sendMessage('stopRequest', [])).catch(function(error) {
      console.warn('%c[messages.js, stopStreamAfterMediaPipelineError]', 'color: gray;', 'Could not stop the stream after a media pipeline error:', error);
    });
  } catch (error) {
    console.warn('%c[messages.js, stopStreamAfterMediaPipelineError]', 'color: gray;', 'Could not stop the stream after a media pipeline error:', error);
  }
}

// Rolling one-minute history for the performance statistics graph.
var performanceStatsGraphSamples = [];
// Reused scratch storage for percentile calculations during graph redraws.
var performanceStatsRttSortValues = [];
var performanceStatsHostLatencySortValues = [];
var performanceStatsHostLatencyLatest = null;
var performanceStatsCaptureTimingSupported = null;
var performanceStatsCaptureTimingLatest = null;
var performanceStatsPendingFirstReveal = false;
var performanceStatsInitialSnapshotReady = false;
var performanceStatsSnapshotComplete = false;
var performanceStatsEnabled = null;
var performanceStatsInitialPreference = null;
var performanceStatsCollectionRequested = false;
// Serialize overlay transitions until the panel reaches a stable visible/hidden state.
var performanceStatsOverlayTransition = 'idle';
var performanceStatsPendingSnapshot = null;
var performanceStatsSessionInfoText = null;
var performanceStatsFirstRevealAt = 0;
var performanceStatsRevealTimer = null;
var performanceStatsFirstRevealTimeout = null;
var performanceStatsFirstRevealRequestReady = false;
var performanceStatsFirstRevealForced = false;
var performanceStatsOverlayElements = null;
var performanceStatsOverlayCanvasWidth = null;
var performanceStatsOverlayBackground = null;
var performanceStatsCaptureTimingPresentationState = null;
var performanceStatsCaptureTimingRowVisible = false;
var performanceStatsCaptureTimingRowPresentationInitialized = false;
var performanceStatsPresentationInitialized = false;
var performanceStatsFirstRevealCompleted = false;
var performanceStatsOverlayVisible = false;
var performanceStatsNetworkLookupStarted = false;
var performanceStatsNetworkStatusReady = false;
var performanceStatsGameModeStatusReady = false;
var performanceStatsSlowOpusStatusReady = false;
var PERFORMANCE_STATS_TEXT_ROW_CAPACITY = 64;

// Keep the existing 70% panel opacity as the default for older installations.
if (window._performanceStatsOverlayOpacity == null) {
  window._performanceStatsOverlayOpacity = 70;
}

function getPerformanceStatsOverlayBackground() {
  if (performanceStatsOverlayBackground !== null) return performanceStatsOverlayBackground;
  var opacity = Number(window._performanceStatsOverlayOpacity);
  if (!Number.isFinite(opacity)) opacity = 70;
  opacity = Math.max(0, Math.min(100, opacity));
  performanceStatsOverlayBackground = 'rgba(0, 0, 0, ' + (opacity / 100) + ')';
  return performanceStatsOverlayBackground;
}

const PERFORMANCE_STATS_GRAPH_SECONDS = 60;
const PERFORMANCE_STATS_GRAPH_HEIGHT = 160;
const PERFORMANCE_STATS_CAPTURE_GRAPH_HEIGHT = 80;

function comparePerformanceStatsNumbers(a, b) { return a - b; }

const PERFORMANCE_STATS_HOST_GRAPH_SERIES = [
  { key: 'min', color: '#4fc3f7', label: 'Host latency minimum' },
  { key: 'max', color: '#ff7043', label: 'Host latency maximum' },
  { key: 'avg', color: '#c084fc', label: 'Host latency average' }
];

const PERFORMANCE_STATS_GRAPH_COLORS = {
  good: '#35c879',
  warning: '#f2cc45',
  elevated: '#ff9638',
  critical: '#ff4d4f',
  unavailable: '#858b96'
};

function resetPerformanceStatsGraph() {
  performanceStatsGraphSamples.length = 0;
  performanceStatsRttSortValues.length = 0;
  performanceStatsHostLatencySortValues.length = 0;
  performanceStatsHostLatencyLatest = null;
  performanceStatsCaptureTimingSupported = null;
  performanceStatsCaptureTimingLatest = null;
  performanceStatsCaptureTimingPresentationState = null;
  performanceStatsCaptureTimingRowVisible = false;
  performanceStatsCaptureTimingRowPresentationInitialized = false;
  performanceStatsOverlayCanvasWidth = null;
  performanceStatsPendingFirstReveal = false;
  performanceStatsInitialSnapshotReady = false;
  performanceStatsSnapshotComplete = false;
  performanceStatsPendingSnapshot = null;
  performanceStatsSessionInfoText = null;
  performanceStatsFirstRevealAt = 0;
  performanceStatsFirstRevealForced = false;
  performanceStatsFirstRevealRequestReady = false;
  if (performanceStatsFirstRevealTimeout !== null) {
    window.clearTimeout(performanceStatsFirstRevealTimeout);
    performanceStatsFirstRevealTimeout = null;
  }
  if (performanceStatsRevealTimer !== null) {
    window.clearTimeout(performanceStatsRevealTimer);
    performanceStatsRevealTimer = null;
  }
}

/**
 * Shared UI preamble for every stream termination path. Hide and lock
 * diagnostics before either engine begins teardown; streamTerminated calls
 * the same helper again to cover unsolicited/remote termination.
 */
function hidePerformanceStatsForStreamTermination() {
  performanceStatsOverlayTransition = 'idle';
  performanceStatsStreamTerminated = true;
  performanceStatsCollectionRequested = false;
  performanceStatsEnabled = false;
  performanceStatsInitialPreference = null;
  var overlay = document.getElementById('performance-stats');
  if (overlay && typeof cancelUiElementFade === 'function') cancelUiElementFade(overlay);
  if (typeof hideUiLayerImmediately === 'function') {
    hideUiLayerImmediately('stream-diagnostics-layer');
  } else if (typeof hideStreamDiagnosticsLayer === 'function') {
    hideStreamDiagnosticsLayer();
  }
  $('#connection-warnings').css('display', 'none').text('');
  $('#performance-stats').css('display', 'none').text('');
  resetPerformanceStatsOverlayElementsCache();
  resetPerformanceStatsGraph();
  performanceStatsPresentationInitialized = false;
  performanceStatsFirstRevealCompleted = false;
  performanceStatsOverlayVisible = false;
  performanceStatsOverlayBackground = null;
  performanceStatsNetworkLookupStarted = false;
  performanceStatsNetworkStatusReady = false;
  performanceStatsGameModeStatusReady = false;
  performanceStatsSlowOpusStatusReady = false;
}

// Reveal only after one completed initial statistics snapshot contains at least
// one available value and the stream transition has completely disappeared.
function revealPerformanceStatsOverlayWhenReady() {
  if (!performanceStatsPendingFirstReveal || performanceStatsStreamTerminated ||
      !performanceStatsInitialSnapshotReady) return;

  // A new stream explicitly marks its transition as pending before startup.
  // Do not infer completion from CSS display: the authoritative flag is set only
  // by the transition's afterHidden callback, once its fade-out has completed.
  if (window._streamTransitionHiddenForSession === false) return;

  // Retain a DOM fallback for launch paths that do not publish a session flag.
  var transitionLayer = document.getElementById('stream-transition-layer');
  if (transitionLayer && window.getComputedStyle(transitionLayer).display !== 'none') {
    if (performanceStatsRevealTimer === null) {
      performanceStatsRevealTimer = window.setTimeout(function() {
        performanceStatsRevealTimer = null;
        revealPerformanceStatsOverlayWhenReady();
      }, 50);
    }
    return;
  }

  var overlay = document.getElementById('performance-stats');
  if (!overlay) return;

  var text = overlay.querySelector('.performance-stats-text');
  if (!performanceStatsFirstRevealForced && (!text || !text.textContent.trim())) return;

  performanceStatsPendingFirstReveal = false;
  performanceStatsFirstRevealAt = 0;
  performanceStatsFirstRevealCompleted = true;
  if (performanceStatsFirstRevealTimeout !== null) {
    window.clearTimeout(performanceStatsFirstRevealTimeout);
    performanceStatsFirstRevealTimeout = null;
  }
  performanceStatsOverlayVisible = true;
  overlay.style.visibility = 'visible';
  fadeInUiElement(overlay, 'inline-block', function() {
    if (performanceStatsOverlayTransition === 'opening' &&
        performanceStatsCollectionRequested && performanceStatsOverlayVisible) {
      performanceStatsOverlayTransition = 'idle';
    }
  });
}

// JavaScript owns both overlay request points: the completed startup transition
// and the explicit menu/keyboard toggle. Backend messages only carry data.
function abortPerformanceStatsOverlayRequest() {
  if (!performanceStatsCollectionRequested) return;
  performanceStatsCollectionRequested = false;
  performanceStatsOverlayTransition = 'idle';
  performanceStatsEnabled = false;
  performanceStatsPendingFirstReveal = false;
  performanceStatsFirstRevealCompleted = false;
  performanceStatsInitialSnapshotReady = false;
  performanceStatsSnapshotComplete = false;
  performanceStatsPendingSnapshot = null;
  cancelPendingPerformanceStatsFirstReveal();
  var overlay = document.getElementById('performance-stats');
  performanceStatsOverlayVisible = false;
  if (overlay) {
    if (typeof cancelUiElementFade === 'function') cancelUiElementFade(overlay);
    overlay.style.display = 'none';
    overlay.style.opacity = '0';
    overlay.style.visibility = 'hidden';
    overlay.style.background = 'transparent';
  }
}

function setPerformanceStatsCollectionEnabled(enabled) {
  if (window._activeStreamingEngine === 'ESPLUSPLAYER') {
    if (window.ESPlusPlayerTransport && typeof window.ESPlusPlayerTransport.toggleStats === 'function') {
      window.ESPlusPlayerTransport.toggleStats().catch(function(error) {
        console.warn('[messages.js] Could not change WMP statistics collection:', error);
        if (enabled) abortPerformanceStatsOverlayRequest();
      });
    } else if (enabled) {
      abortPerformanceStatsOverlayRequest();
    }
  } else if (typeof Module !== 'undefined' && typeof Module.toggleStats === 'function') {
    Module.toggleStats();
  } else if (enabled) {
    abortPerformanceStatsOverlayRequest();
  }
}

function requestPerformanceStatsOverlay() {
  if (performanceStatsStreamTerminated || performanceStatsCollectionRequested ||
      performanceStatsOverlayTransition !== 'idle') return;
  performanceStatsOverlayTransition = 'opening';
  performanceStatsCollectionRequested = true;
  performanceStatsEnabled = true;
  performanceStatsPendingFirstReveal = true;
  performanceStatsFirstRevealCompleted = false;
  performanceStatsInitialSnapshotReady = false;
  performanceStatsSnapshotComplete = false;
  performanceStatsPendingSnapshot = null;
  performanceStatsFirstRevealForced = false;
  performanceStatsFirstRevealRequestReady = true;

  var overlay = document.getElementById('performance-stats');
  if (overlay) {
    // A previous hide animation must not complete after this new open request.
    if (typeof cancelUiElementFade === 'function') cancelUiElementFade(overlay);
    overlay.style.display = 'inline-block';
    overlay.style.opacity = '0';
    overlay.style.visibility = 'hidden';
    overlay.style.background = getPerformanceStatsOverlayBackground();
  }

  schedulePerformanceStatsFirstRevealTimeout();
  setPerformanceStatsCollectionEnabled(true);
}

function hidePerformanceStatsOverlay() {
  if (!performanceStatsCollectionRequested || performanceStatsOverlayTransition !== 'idle') return;
  performanceStatsOverlayTransition = 'closing';
  performanceStatsCollectionRequested = false;
  performanceStatsEnabled = false;
  performanceStatsPendingFirstReveal = false;
  performanceStatsFirstRevealCompleted = false;
  performanceStatsInitialSnapshotReady = false;
  performanceStatsSnapshotComplete = false;
  performanceStatsPendingSnapshot = null;
  cancelPendingPerformanceStatsFirstReveal();

  var overlay = document.getElementById('performance-stats');
  performanceStatsOverlayVisible = false;
  if (overlay) {
    fadeOutUiElement(overlay, function() {
      if (!performanceStatsCollectionRequested && !performanceStatsOverlayVisible) {
        overlay.style.background = 'transparent';
      }
      if (performanceStatsOverlayTransition === 'closing' &&
          !performanceStatsCollectionRequested && !performanceStatsOverlayVisible) {
        performanceStatsOverlayTransition = 'idle';
      }
    });
  }
  setPerformanceStatsCollectionEnabled(false);
}

function togglePerformanceStatsOverlay() {
  if (performanceStatsOverlayTransition !== 'idle') return;
  if (performanceStatsCollectionRequested) hidePerformanceStatsOverlay();
  else requestPerformanceStatsOverlay();
}

// Called only after the startup transition has completely disappeared.
function onPerformanceStatsStreamTransitionHidden() {
  if (performanceStatsInitialPreference === true) requestPerformanceStatsOverlay();
  if (performanceStatsCollectionRequested && performanceStatsInitialSnapshotReady) {
    revealPerformanceStatsOverlayWhenReady();
  }
}

function schedulePerformanceStatsFirstRevealTimeout() {
  if (performanceStatsFirstRevealTimeout !== null || performanceStatsFirstRevealCompleted ||
      performanceStatsStreamTerminated) return;

  if (!performanceStatsFirstRevealRequestReady) return;

  // Resolve session indicators in parallel with the first statistics window.
  // For EMSS, Game Mode is confirmed by the effective latency mode reported by
  // the native stream startup path, never inferred from the user's preference.
  // Apply immutable indicator states only when the overlay is requested.
  setPerformanceStatsPill('game', window._confirmedGameMode);
  setPerformanceStatsPill('emss', window._activeStreamingEngine === 'EMSS');
  setPerformanceStatsPill('wmp', window._activeStreamingEngine === 'ESPLUSPLAYER');
  if (performanceStatsSlowOpusStatusReady) {
    var slowOpusIndicator = document.querySelector('#performance-stats .performance-stats-slow-opus');
    if (slowOpusIndicator) {
      setPerformanceStatsElementDisplay(slowOpusIndicator,
        window._slowOpusDecoderActive ? 'table' : 'none');
    }
  }
  // Tizen's network lookup is asynchronous. Start it as soon as the overlay is
  // requested so it can complete while the first statistics snapshot is built.
  if (!performanceStatsNetworkLookupStarted) {
    updatePerformanceStatsNetworkPills(function() {
      if (performanceStatsSnapshotComplete && performanceStatsPendingFirstReveal) {
        handlePerformanceStatsSnapshotComplete('StatsSnapshotMsg: 1');
      }
    });
  }

  performanceStatsFirstRevealTimeout = window.setTimeout(function() {
    performanceStatsFirstRevealTimeout = null;
    if (!performanceStatsPendingFirstReveal || performanceStatsFirstRevealCompleted ||
        performanceStatsStreamTerminated) return;

    // Missing snapshot markers, negotiated status messages, HQ confirmation,
    // or platform network information must not suppress the diagnostics panel.
    performanceStatsFirstRevealForced = true;
    performanceStatsSnapshotComplete = true;
    if (window._activeStreamingEngine === 'EMSS') {
      performanceStatsGameModeStatusReady = true;
    }
    performanceStatsSlowOpusStatusReady = true;
    performanceStatsNetworkStatusReady = true;
    if (!performanceStatsPendingSnapshot) performanceStatsPendingSnapshot = {};
    handlePerformanceStatsSnapshotComplete('StatsSnapshotMsg: 1', true);

    // Last-resort fallback may bypass missing data, but it must go through
    // the same transition-layer guard as the normal reveal path.
    if (!performanceStatsFirstRevealCompleted) {
      performanceStatsInitialSnapshotReady = true;
      revealPerformanceStatsOverlayWhenReady();
    }
  }, 3000);
}

function cancelPendingPerformanceStatsFirstReveal() {
  if (performanceStatsFirstRevealCompleted) return;
  if (performanceStatsFirstRevealTimeout !== null) {
    window.clearTimeout(performanceStatsFirstRevealTimeout);
    performanceStatsFirstRevealTimeout = null;
  }
  performanceStatsFirstRevealRequestReady = false;
  performanceStatsFirstRevealForced = false;
  performanceStatsPendingFirstReveal = false;
  performanceStatsPendingSnapshot = null;
  performanceStatsSnapshotComplete = false;
  performanceStatsFirstRevealAt = 0;
  if (performanceStatsRevealTimer !== null) {
    window.clearTimeout(performanceStatsRevealTimer);
    performanceStatsRevealTimer = null;
  }
}

// Avoid collecting samples or drawing canvases while the diagnostics overlay is hidden.
function isPerformanceStatsOverlayVisible() {
  return performanceStatsOverlayVisible;
}

// Compact negotiated/session indicators shown in the performance overlay.
var PERFORMANCE_STATS_PILL_DEFINITIONS = [
  ['emss', 'EMSS'], ['wmp', 'WMP nat.'], ['h264', 'H264'], ['hevc', 'HEVC'],
  ['av1', 'AV1'], ['hdr', 'HDR'], ['opus', 'OPUS'], ['dd', 'DD'],
  ['ddplus', 'DD+'], ['pcm', 'PCM'], ['harddec', 'Hard dec.'], ['softdec', 'Soft dec.'],
  ['stereo', 'Stereo'], ['51', '5.1'], ['71', '7.1'], ['wifi', 'WiFi'],
  ['eth', 'Eth.'], ['game', 'Game']
];
window._performanceStatsPillState = window._performanceStatsPillState || {};
function setPerformanceStatsPill(name, active) {
  if (!Object.prototype.hasOwnProperty.call(window._performanceStatsPillState, name)) return;
  window._performanceStatsPillState[name] = active === true;
  var pill = document.querySelector('#performance-stats .performance-stats-pill[data-pill="' + name + '"]');
  if (pill && pill.classList.contains('is-active') !== (active === true)) pill.classList.toggle('is-active', active === true);
}
function resetPerformanceStatsPills() {
  PERFORMANCE_STATS_PILL_DEFINITIONS.forEach(function(def) {
    window._performanceStatsPillState[def[0]] = false;
  });
  var pills = document.querySelectorAll('#performance-stats .performance-stats-pill');
  Array.prototype.forEach.call(pills, function(pill) { pill.classList.remove('is-active', 'is-soft-active'); });
}
function updatePerformanceStatsNetworkPills(onComplete) {
  if (performanceStatsNetworkLookupStarted) return;
  performanceStatsNetworkLookupStarted = true;
  var finish = function() {
    performanceStatsNetworkStatusReady = true;
    if (typeof onComplete === 'function') onComplete();
  };
  if (typeof tizen === 'undefined' || !tizen.systeminfo ||
      typeof tizen.systeminfo.getPropertyValue !== 'function') {
    finish();
    return;
  }
  try {
    tizen.systeminfo.getPropertyValue('NETWORK', function(networkInfo) {
      var type = networkInfo && networkInfo.networkType ? String(networkInfo.networkType).toUpperCase() : '';
      var isWifi = type.indexOf('WIFI') !== -1;
      var isEthernet = type.indexOf('ETHERNET') !== -1 || type.indexOf('ETH') === 0;
      setPerformanceStatsPill('wifi', isWifi);
      setPerformanceStatsPill('eth', isEthernet);
      finish();
    }, function() {
      // An unavailable platform result is a definitive inactive state for this session.
      finish();
    });
  } catch (e) {
    // SystemInfo can be unavailable on some firmware versions.
    finish();
  }
}
function updatePerformanceStatsAudioInputLabel(inputCodec, outputCodec) {
  // The first presentation fixes the visible row composition for this session.
  if (performanceStatsPresentationInitialized) return;
  var inputLabel = inputCodec === 'AC3' ? 'AC-3' :
    (inputCodec === 'EAC3' ? 'E-AC-3' : inputCodec);
  var outputLabel = outputCodec === 'AC3' ? 'AC-3' :
    (outputCodec === 'EAC3' ? 'E-AC-3' : outputCodec);
  if (!/^(OPUS|AC-3|E-AC-3)$/.test(inputLabel) ||
      !/^(OPUS|AC-3|E-AC-3|PCM)$/.test(outputLabel)) return;

  var showInput = inputLabel !== outputLabel;
  if (typeof performanceStatsSessionInfoText === 'string') {
    var cachedLines = performanceStatsSessionInfoText.split('\n')
      .filter(function(line) { return line.indexOf('Audio input:') !== 0; });
    if (showInput) {
      var audioIndex = cachedLines.findIndex(function(line) {
        return line.indexOf('Audio stream:') === 0;
      });
      if (audioIndex >= 0) cachedLines.splice(audioIndex + 1, 0, 'Audio input: ' + inputLabel);
    }
    performanceStatsSessionInfoText = cachedLines.join('\n');
  }

  var elements = performanceStatsOverlayElements;
  if (!elements || !elements.textRows) return;
  var slot = null;
  for (var i = 0; i < elements.textRows.length; i++) {
    if (elements.textRows[i].kind === 'audioInput') {
      slot = elements.textRows[i];
      break;
    }
  }
  if (!slot && showInput) {
    for (var j = 0; j < elements.textRows.length; j++) {
      if (elements.textRows[j].kind === 'empty') {
        slot = elements.textRows[j];
        break;
      }
    }
  }
  if (!slot) return;

  if (!showInput) {
    slot.kind = 'empty';
    slot.hasLabel = false;
    setPerformanceStatsElementDisplay(slot.separator, 'none');
    setPerformanceStatsElementDisplay(slot.row, 'none');
    return;
  }

  slot.kind = 'audioInput';
  slot.hasLabel = true;
  slot.valueStart = 0;
  slot.row.className = 'performance-stats-row';
  setPerformanceStatsElementDisplay(slot.separator, 'none');
  setPerformanceStatsElementDisplay(slot.row, '');
  setPerformanceStatsElementDisplay(slot.label, '');
  setPerformanceStatsElementDisplay(slot.hq, 'none');
  setPerformanceStatsElementDisplay(slot.hdr, 'none');
  setPerformanceStatsElementDisplay(slot.modeGroup, 'none');
  setPerformanceStatsTextNode(slot.labelText, t('Audio input:'));
  setPerformanceStatsTextNode(slot.prefixText, inputLabel);
  setPerformanceStatsTextNode(slot.middleText, '');
  setPerformanceStatsTextNode(slot.suffixText, '');
}
function updatePerformanceStatsAudioCodecLabel(codec) {
  var displayCodec = codec === 'AC3' ? 'AC-3' :
    (codec === 'EAC3' ? 'E-AC-3' : codec);
  if (!displayCodec || !/^(OPUS|AC-3|E-AC-3|PCM)$/.test(displayCodec)) return;

  if (typeof performanceStatsSessionInfoText === 'string') {
    performanceStatsSessionInfoText = performanceStatsSessionInfoText.replace(
      /(^Audio stream:\s*)(?:OPUS|AC-3|E-AC-3|PCM)(?=\||\s|$)/im,
      function(match, prefix) { return prefix + displayCodec; }
    );
  }

  var elements = performanceStatsOverlayElements;
  if (elements && elements.textRows) {
    for (var i = 0; i < elements.textRows.length; i++) {
      var slot = elements.textRows[i];
      if (slot.kind !== 'audio' || !slot.prefixText) continue;
      var currentPrefix = slot.prefixText.nodeValue || '';
      setPerformanceStatsTextNode(
        slot.prefixText,
        currentPrefix.replace(/^\S+/, displayCodec)
      );
      break;
    }
  }

  if (window._activeStreamingEngine === 'ESPLUSPLAYER' &&
      window._esplusActiveAudioInputCodec) {
    updatePerformanceStatsAudioInputLabel(window._esplusActiveAudioInputCodec, displayCodec);
  }
}
function updatePerformanceStatsPillsFromNegotiatedAudio(message) {
  var values = String(message || '').split('|');
  var codec = values[0];
  // WMP publishes the codec actually submitted to ESPlusPlayer. Prefer it
  // over the negotiated host codec so software decode is shown as PCM.
  if (window._activeStreamingEngine === 'ESPLUSPLAYER' &&
      window._esplusActiveAudioCodec) {
    codec = window._esplusActiveAudioCodec === 'AC-3' ? 'AC3' :
      (window._esplusActiveAudioCodec === 'E-AC-3' ? 'EAC3' :
        window._esplusActiveAudioCodec);
  }
  updatePerformanceStatsAudioCodecLabel(codec);
  var channels = Number(values[1]);
  setPerformanceStatsPill('opus', codec === 'OPUS');
  setPerformanceStatsPill('dd', codec === 'AC3');
  setPerformanceStatsPill('ddplus', codec === 'EAC3');
  setPerformanceStatsPill('pcm', codec === 'PCM');
  setPerformanceStatsPill('stereo', channels === 2);
  setPerformanceStatsPill('51', channels === 6);
  setPerformanceStatsPill('71', channels === 8);
}
function setPerformanceStatsElementDisplay(element, display) {
  if (element && element.style.display !== display) element.style.display = display;
}
function setPerformanceStatsTextNode(node, value) {
  if (node && node.nodeValue !== value) node.nodeValue = value;
}
function createPerformanceStatsTextRow(textElement) {
  var separator = document.createElement('div');
  separator.className = 'performance-stats-separator';
  separator.setAttribute('aria-hidden', 'true');
  separator.style.display = 'none';
  textElement.appendChild(separator);
  var row = document.createElement('div');
  row.className = 'performance-stats-row';
  row.style.display = 'none';
  var label = document.createElement('span');
  label.className = 'performance-stats-label';
  var labelText = document.createTextNode('');
  label.appendChild(labelText);
  var value = document.createElement('span');
  value.className = 'performance-stats-value';
  var prefixText = document.createTextNode('');  var hq = document.createElement('sup');
  hq.className = 'performance-stats-audio-hq';
  hq.style.display = 'none';
  hq.textContent = 'HQ';
  var middleText = document.createTextNode('');
  var hdr = document.createElement('span');
  hdr.className = 'performance-stats-hdr-rainbow';
  hdr.style.display = 'none';
  hdr.textContent = 'HDR';
  var modeGroup = document.createElement('span');
  modeGroup.className = 'performance-stats-audio-mode-group';
  modeGroup.style.display = 'none';
  var modeOpenText = document.createTextNode('[');
  var modeIcon = document.createElement('i');
  modeIcon.className = 'material-icons performance-stats-audio-mode-icon';
  modeIcon.setAttribute('aria-hidden', 'true');
  var modeIconText = document.createTextNode('');
  modeIcon.appendChild(modeIconText);
  var modeText = document.createTextNode('');
  modeGroup.appendChild(modeOpenText);
  modeGroup.appendChild(modeIcon);
  modeGroup.appendChild(modeText);
  var suffixText = document.createTextNode('');
  value.appendChild(prefixText);
  value.appendChild(hq);
  value.appendChild(middleText);
  value.appendChild(hdr);
  value.appendChild(modeGroup);
  value.appendChild(suffixText);
  row.appendChild(label);
  row.appendChild(value);
  textElement.appendChild(row);
  return {separator:separator,row:row,label:label,labelText:labelText,value:value,
    prefixText:prefixText,hq:hq,middleText:middleText,hdr:hdr,modeGroup:modeGroup,
    modeIcon:modeIcon,modeIconText:modeIconText,modeText:modeText,suffixText:suffixText};
}
function ensurePerformanceStatsOverlayElements() {
  var container = document.getElementById('performance-stats');
  if (!container) return null;
  if (performanceStatsOverlayElements && performanceStatsOverlayElements.container === container &&
      performanceStatsOverlayElements.text.parentNode === container) return performanceStatsOverlayElements;

  // One-time construction before the first reveal. Runtime updates reuse these nodes.
  container.textContent = '';
  var pillsRow = document.createElement('div');
  pillsRow.className = 'performance-stats-pills';
  pillsRow.setAttribute('aria-label', 'Stream feature indicators');
  PERFORMANCE_STATS_PILL_DEFINITIONS.forEach(function(def) {
    var pill = document.createElement('span');
    pill.className = 'performance-stats-pill';
    pill.dataset.pill = def[0];
    pill.textContent = def[1];
    if (window._performanceStatsPillState[def[0]] === true) pill.classList.add('is-active');
    pillsRow.appendChild(pill);
  });
  var slowOpusIndicator = document.createElement('div');
  slowOpusIndicator.className = 'performance-stats-slow-opus';
  slowOpusIndicator.textContent = 'SLOW OPUS ACTIVE';
  slowOpusIndicator.setAttribute('aria-label',
    'The learned slow Opus decoder preference is active for this session');
  slowOpusIndicator.style.display = window._slowOpusDecoderActive === true ? 'table' : 'none';

  var engineElement = document.createElement('div');
  engineElement.className = 'performance-stats-row performance-stats-engine';
  var engineLabel = document.createElement('span');
  engineLabel.className = 'performance-stats-label';
  var engineLabelText = document.createTextNode('');
  engineLabel.appendChild(engineLabelText);
  var engineValue = document.createElement('span');
  engineValue.className = 'performance-stats-value';
  var engineValueText = document.createTextNode('');
  engineValue.appendChild(engineValueText);
  engineElement.appendChild(engineLabel);
  engineElement.appendChild(engineValue);

  var textElement = document.createElement('div');
  textElement.className = 'performance-stats-text';
  var textRows = [];
  for (var rowIndex = 0; rowIndex < PERFORMANCE_STATS_TEXT_ROW_CAPACITY; rowIndex++) {
    textRows.push(createPerformanceStatsTextRow(textElement));
  }
  var captureTimingRow = document.createElement('div');
  captureTimingRow.id = 'performance-stats-capture-timing-row';
  captureTimingRow.className = 'performance-stats-row';
  captureTimingRow.style.display = 'none';
  var captureTimingLabel = document.createElement('span');
  captureTimingLabel.className = 'performance-stats-label';
  captureTimingLabel.textContent = t('Host-client latency:');
  var captureTimingValue = document.createElement('span');
  captureTimingValue.className = 'performance-stats-value';
  var captureTimingValueText = document.createTextNode('');
  captureTimingValue.appendChild(captureTimingValueText);
  captureTimingRow.appendChild(captureTimingLabel);
  captureTimingRow.appendChild(captureTimingValue);
  textElement.appendChild(captureTimingRow);

  var canvas = document.createElement('canvas');
  canvas.id = 'performance-stats-graph';
  canvas.setAttribute('role', 'img');
  canvas.setAttribute('aria-label', t('Network latency (RTT, ms)'));
  canvas.style.display = 'block';
  canvas.style.width = '0px';
  canvas.style.minWidth = '100%';
  canvas.style.height = PERFORMANCE_STATS_GRAPH_HEIGHT + 'px';
  canvas.style.marginTop = '16px';
  var hostCanvas = document.createElement('canvas');
  hostCanvas.id = 'performance-stats-host-graph';
  hostCanvas.setAttribute('role', 'img');
  hostCanvas.setAttribute('aria-label', t('Host processing latency (ms)'));
  hostCanvas.style.display = 'block';
  hostCanvas.style.width = '0px';
  hostCanvas.style.minWidth = '100%';
  hostCanvas.style.height = PERFORMANCE_STATS_GRAPH_HEIGHT + 'px';
  hostCanvas.style.marginTop = '16px';
  var captureCanvas = document.createElement('canvas');
  captureCanvas.id = 'performance-stats-capture-graph';
  captureCanvas.setAttribute('role', 'img');
  captureCanvas.setAttribute('aria-label', t('Host-client latency'));
  captureCanvas.style.display = 'none';
  captureCanvas.style.width = '0px';
  captureCanvas.style.minWidth = '100%';
  captureCanvas.style.height = PERFORMANCE_STATS_CAPTURE_GRAPH_HEIGHT + 'px';
  captureCanvas.style.marginTop = '16px';
  var captureWaiting = document.createElement('div');
  captureWaiting.id = 'performance-stats-capture-waiting';
  captureWaiting.className = 'performance-stats-capture-waiting';
  captureWaiting.style.display = 'none';
  captureWaiting.style.width = '0px';
  captureWaiting.style.minWidth = '100%';
  var captureSpinner = document.createElement('span');
  captureSpinner.className = 'performance-stats-capture-spinner';
  captureSpinner.setAttribute('aria-hidden', 'true');
  var captureWaitingText = document.createElement('span');
  captureWaitingText.textContent = t('Waiting for clock synchronization');
  captureWaiting.appendChild(captureSpinner);
  captureWaiting.appendChild(captureWaitingText);
  var encryptionStatus = document.createElement('div');
  encryptionStatus.id = 'performanceStatsEncryptionStatus';
  encryptionStatus.className = 'stream-encryption-status performance-stats-encryption-status';
  encryptionStatus.setAttribute('aria-live', 'polite');
  var encryptionIcon = document.createElement('i');
  encryptionIcon.id = 'performanceStatsEncryptionIcon';
  encryptionIcon.className = 'stream-encryption-icon material-icons';
  encryptionIcon.setAttribute('aria-hidden', 'true');
  encryptionIcon.textContent = 'lock';
  var encryptionMessage = document.createElement('span');
  encryptionMessage.id = 'performanceStatsEncryptionMessage';
  encryptionMessage.appendChild(document.createTextNode(''));
  encryptionStatus.appendChild(encryptionIcon);
  encryptionStatus.appendChild(encryptionMessage);

  // The graph order is fixed at creation and never repaired or changed at runtime.
  container.appendChild(pillsRow);
  container.appendChild(slowOpusIndicator);
  container.appendChild(engineElement);
  container.appendChild(textElement);
  container.appendChild(captureWaiting);
  container.appendChild(captureCanvas);
  container.appendChild(canvas);
  container.appendChild(hostCanvas);
  container.appendChild(encryptionStatus);
  var activeEngine = window._activeStreamingEngine;
  setPerformanceStatsTextNode(engineLabelText, activeEngine ? 'Motor:' : '');
  setPerformanceStatsTextNode(engineValueText, activeEngine === 'ESPLUSPLAYER'
    ? t('Native') : activeEngine === 'EMSS' ? 'EMSS' : '');
  performanceStatsOverlayElements = {
    container:container,text:textElement,textRows:textRows,captureTimingRow:captureTimingRow,
    captureTimingValueText:captureTimingValueText,canvas:canvas,hostCanvas:hostCanvas,
    captureCanvas:captureCanvas,captureWaiting:captureWaiting,encryptionStatus:encryptionStatus,
    engineLabelText:engineLabelText,engineValueText:engineValueText,
    slowOpusIndicator:slowOpusIndicator,pillsRow:pillsRow
  };
  if (typeof currentStreamEncryptionStatus === 'number' && currentStreamEncryptionStatus >= 0 &&
      typeof renderStreamEncryptionStatus === 'function') {
    renderStreamEncryptionStatus(currentStreamEncryptionStatus, ['performanceStatsEncryptionStatus']);
  }
  return performanceStatsOverlayElements;
}
function resetPerformanceStatsOverlayElementsCache() {
  performanceStatsOverlayElements = null;
}
function getPerformanceStatsOverlayCanvasWidth(elements) {
  if (Number.isFinite(performanceStatsOverlayCanvasWidth)) return performanceStatsOverlayCanvasWidth;
  var style = window.getComputedStyle ? window.getComputedStyle(elements.container) : null;
  var padding = style ? (parseFloat(style.paddingLeft) || 0) + (parseFloat(style.paddingRight) || 0) : 0;
  var available = Math.round(elements.container.clientWidth - padding);
  performanceStatsOverlayCanvasWidth = Math.max(1, available || elements.container.clientWidth || 300);
  return performanceStatsOverlayCanvasWidth;
}

function getPerformanceStatsGraphColor(sample) {
  if (sample.droppedFrames > 0 || sample.rtt >= 20 || sample.variance >= 50) {
    return PERFORMANCE_STATS_GRAPH_COLORS.critical;
  }
  if (sample.rtt >= 10 || sample.variance >= 25) {
    return PERFORMANCE_STATS_GRAPH_COLORS.elevated;
  }
  if (sample.rtt >= 5 || sample.variance >= 10) {
    return PERFORMANCE_STATS_GRAPH_COLORS.warning;
  }
  if (sample.rtt <= 0) {
    return PERFORMANCE_STATS_GRAPH_COLORS.unavailable;
  }
  return PERFORMANCE_STATS_GRAPH_COLORS.good;
}

function drawPerformanceStatsGraph(elements, width) {
  elements = elements || ensurePerformanceStatsOverlayElements();
  if (!elements) return;

  var canvas = elements.canvas;
  // Canvas intrinsic dimensions must never feed back into the overlay's layout width.
  width = Number.isFinite(width) ? width : getPerformanceStatsOverlayCanvasWidth(elements);

  var context = canvas.getContext('2d');
  if (!context) return;

  context.font = '12px sans-serif';
  var graphTitle = t('Network latency (RTT, ms)');

  // Numeric thresholds make the color scale legible without adding untranslated UI strings.
  var legend = [
    { color: PERFORMANCE_STATS_GRAPH_COLORS.good, label: '<5' },
    { color: PERFORMANCE_STATS_GRAPH_COLORS.warning, label: '5–9' },
    { color: PERFORMANCE_STATS_GRAPH_COLORS.elevated, label: '10–19' },
    { color: PERFORMANCE_STATS_GRAPH_COLORS.critical, label: '20+ !' }
  ];
  var fecLegend = [
    { color: PERFORMANCE_STATS_GRAPH_COLORS.warning, label: t('FEC recovery') },
    { color: PERFORMANCE_STATS_GRAPH_COLORS.critical, label: t('FEC error') }
  ];

  // Keep the legend inside the existing overlay width; never resize its container.
  if (canvas.width !== width) canvas.width = width;
  if (canvas.height !== PERFORMANCE_STATS_GRAPH_HEIGHT) canvas.height = PERFORMANCE_STATS_GRAPH_HEIGHT;
  context = canvas.getContext('2d');
  if (!context) return;

  var height = PERFORMANCE_STATS_GRAPH_HEIGHT;
  context.clearRect(0, 0, width, height);
  context.textBaseline = 'middle';
  context.font = '12px sans-serif';
  context.fillStyle = 'rgba(255,255,255,0.95)';
  context.fillText(graphTitle, 4, 9);

  var legendX = 4 + context.measureText(graphTitle).width + 14;
  legend.forEach(function(item) {
    context.fillStyle = item.color;
    context.fillRect(legendX, 5, 8, 8);
    context.fillStyle = 'rgba(255,255,255,0.92)';
    context.fillText(item.label, legendX + 12, 9);
    legendX += 22 + context.measureText(item.label).width;
  });

  // FEC markers share the RTT legend row; RTT bars keep their existing latency colors.
  context.fillStyle = 'rgba(255,255,255,0.92)';
  context.fillText('|', legendX + 2, 9);
  legendX += context.measureText('|').width + 16;
  fecLegend.forEach(function(item) {
    context.beginPath();
    context.fillStyle = item.color;
    context.arc(legendX + 3, 9, 3, 0, Math.PI * 2);
    context.fill();
    context.fillStyle = 'rgba(255,255,255,0.92)';
    context.fillText(item.label, legendX + 10, 9);
    legendX += 22 + context.measureText(item.label).width;
  });

  var plotLeft = 34;
  var plotRight = width - 4;
  var plotTop = 35;
  var plotBottom = 138;
  var plotHeight = plotBottom - plotTop;
  var plotWidth = Math.max(1, plotRight - plotLeft);

  // Adapt the vertical scale to the recent RTT history. The 95th percentile prevents
  // a single spike from flattening the rest of the graph, while the scale remains
  // high enough to show occasional peaks distinctly. Higher samples saturate at the top.
  var validRttValues = performanceStatsRttSortValues;
  validRttValues.length = 0;
  for (var rttIndex = 0; rttIndex < performanceStatsGraphSamples.length; rttIndex++) {
    var rttValue = performanceStatsGraphSamples[rttIndex].rtt;
    if (rttValue > 0) validRttValues.push(rttValue);
  }
  validRttValues.sort(comparePerformanceStatsNumbers);
  var percentileIndex = Math.max(0, Math.ceil(validRttValues.length * 0.95) - 1);
  var percentileRtt = validRttValues.length ? validRttValues[percentileIndex] : 0;
  var scaleMaximum = Math.max(20, Math.ceil((percentileRtt * 1.2) / 10) * 10);
  var midpointRtt = Math.round(scaleMaximum / 2);

  context.font = '10px sans-serif';
  context.fillStyle = 'rgba(255,255,255,0.85)';
  context.fillText(String(scaleMaximum), 2, plotTop);
  context.fillText(String(midpointRtt), 8, plotTop + plotHeight / 2);
  context.fillText('0', 14, plotBottom);

  context.strokeStyle = 'rgba(255,255,255,0.20)';
  context.lineWidth = 1;
  [plotTop + 0.5, plotTop + plotHeight / 2 + 0.5, plotBottom + 0.5].forEach(function(y) {
    context.beginPath();
    context.moveTo(plotLeft, y);
    context.lineTo(plotRight, y);
    context.stroke();
  });

  var slotWidth = plotWidth / PERFORMANCE_STATS_GRAPH_SECONDS;
  var barWidth = Math.max(1, Math.floor(slotWidth * 0.72));
  var firstSlot = PERFORMANCE_STATS_GRAPH_SECONDS - performanceStatsGraphSamples.length;

  performanceStatsGraphSamples.forEach(function(sample, index) {
    var rtt = Math.max(0, Math.min(scaleMaximum, sample.rtt));
    var barHeight = sample.rtt > 0 ? Math.max(2, rtt / scaleMaximum * plotHeight) : 2;
    if (sample.droppedFrames > 0) barHeight = Math.max(4, barHeight);

    var x = plotLeft + (firstSlot + index) * slotWidth + (slotWidth - barWidth) / 2;
    context.fillStyle = getPerformanceStatsGraphColor(sample);
    context.fillRect(Math.round(x), Math.round(plotBottom - barHeight), barWidth, Math.ceil(barHeight));

    // Only recovered and failed FEC events get markers. Out-of-order packets
    // remain in the numeric statistics line, not as graph markers.
    if (sample.audioFecRecovered > 0 || sample.audioFecFailed > 0) {
      context.beginPath();
      context.fillStyle = sample.audioFecFailed > 0
        ? PERFORMANCE_STATS_GRAPH_COLORS.critical
        : PERFORMANCE_STATS_GRAPH_COLORS.warning;
      context.arc(plotLeft + (firstSlot + index + 0.5) * slotWidth, 149, 3, 0, Math.PI * 2);
      context.fill();
    }
  });
}

function parsePerformanceStatsGraphSample(message) {
  var values = message.replace('GraphMsg: ', '').split(',').map(function(value) {
    return value.trim() === '' ? NaN : Number(value);
  });
  if (values.length < 3 || !values.every(Number.isFinite)) return null;

  // Audio FEC fields are optional and remain unavailable when not supplied.
  var captureTimingSupported = performanceStatsCaptureTimingSupported === true;
  var captureTimingCount = values.length >= 10 ? Math.max(0, values[6]) : 0;
  if (captureTimingSupported && captureTimingCount > 0) {
    // Plot one representative measured value: the minimum in this sample window.
    performanceStatsCaptureTimingLatest = Math.max(0, values[7]) / 1000;
  }
  var captureTiming = captureTimingSupported && Number.isFinite(performanceStatsCaptureTimingLatest)
    ? { value: performanceStatsCaptureTimingLatest }
    : null;

  return {
    rtt: Math.max(0, values[0]),
    variance: Math.max(0, values[1]),
    droppedFrames: Math.max(0, values[2]),
    audioFecRecovered: values.length > 3 && Number.isFinite(values[3]) ? Math.max(0, values[3]) : null,
    audioFecFailed: values.length > 4 && Number.isFinite(values[4]) ? Math.max(0, values[4]) : null,
    audioFecOutOfOrder: values.length > 5 && Number.isFinite(values[5]) ? Math.max(0, values[5]) : null,
    hostLatency: performanceStatsHostLatencyLatest
      ? {
        min: performanceStatsHostLatencyLatest.min,
        max: performanceStatsHostLatencyLatest.max,
        avg: performanceStatsHostLatencyLatest.avg
      }
      : null,
    captureTiming: captureTiming
  };
}

function appendPerformanceStatsGraphSample(sample) {
  if (!sample) return;
  performanceStatsGraphSamples.push(sample);
  if (performanceStatsGraphSamples.length > PERFORMANCE_STATS_GRAPH_SECONDS) {
    performanceStatsGraphSamples.shift();
  }
}

function handlePerformanceStatsGraphMessage(message) {
  var sample = parsePerformanceStatsGraphSample(message);
  if (!sample) return;

  if (!isPerformanceStatsOverlayVisible() && performanceStatsPendingFirstReveal) {
    if (!performanceStatsPendingSnapshot) performanceStatsPendingSnapshot = {};
    performanceStatsPendingSnapshot.graphSample = sample;
    if (performanceStatsSnapshotComplete && performanceStatsPendingSnapshot.statsText) {
      handlePerformanceStatsSnapshotComplete('StatsSnapshotMsg: 1');
    }
    return;
  }
  if (!isPerformanceStatsOverlayVisible()) return;

  try {
    appendPerformanceStatsGraphSample(sample);
    var elements = ensurePerformanceStatsOverlayElements();
    if (!elements) return;
    updatePerformanceStatsCaptureTimingRow(elements.text);
    var width = getPerformanceStatsOverlayCanvasWidth(elements);
    drawPerformanceStatsGraph(elements, width);
    drawHostProcessingLatencyGraph(elements, width);
    drawCaptureTimingLatencyGraph(elements, width);
  } catch (error) {
    console.warn('[messages.js] Unable to render performance statistics graph:', error);
  }
}

function handlePerformanceStatsSnapshotComplete(message, forceReveal) {
  if (performanceStatsStreamTerminated) return;

  var hasValues = message.replace('StatsSnapshotMsg: ', '').trim() === '1';
  if (!hasValues && !forceReveal) return;

  // The native marker may arrive before the first StatMsg. Latch completion
  // and wait for the first payload instead of discarding the initial snapshot.
  performanceStatsSnapshotComplete = true;
  if (!performanceStatsPendingFirstReveal || performanceStatsFirstRevealCompleted ||
      !performanceStatsFirstRevealRequestReady) return;

  var snapshot = performanceStatsPendingSnapshot;
  if (!snapshot && forceReveal) snapshot = {};
  // The first real snapshot is the StatMsg payload plus its completion marker.
  // Graph samples are useful but are not a prerequisite for showing the panel.
  if (!snapshot || (!forceReveal &&
      (!snapshot.statsText || performanceStatsSessionInfoText === null))) return;

  // Freeze the current Slow Opus value on the first presentation attempt.
  // Some hosts never send this optional status; its current value is definitive
  // for this session and must not delay the overlay.
  performanceStatsSlowOpusStatusReady = true;

  // The initial indicator values are resolved when the first reveal is
  // scheduled, independently of the arrival order of statistics messages.
  performanceStatsPendingSnapshot = null;

  try {
    var elements = ensurePerformanceStatsOverlayElements();
    if (!elements) return;

    if (typeof snapshot.statsText === 'string') {
      var initialStatsText = [performanceStatsSessionInfoText || '', snapshot.statsText]
        .filter(function(part) { return part !== ''; }).join('\n');
      renderPerformanceStatsText(
        elements.text,
        translateBackendMessage(initialStatsText),
        initialStatsText
      );
    }
    if (snapshot.hostLatency) {
      performanceStatsHostLatencyLatest = snapshot.hostLatency;
      if (snapshot.graphSample) {
        snapshot.graphSample.hostLatency = {
          min: snapshot.hostLatency.min,
          max: snapshot.hostLatency.max,
          avg: snapshot.hostLatency.avg
        };
      }
    }
    appendPerformanceStatsGraphSample(snapshot.graphSample);
    var width = getPerformanceStatsOverlayCanvasWidth(elements);
    drawPerformanceStatsGraph(elements, width);
    drawHostProcessingLatencyGraph(elements, width);
    drawCaptureTimingLatencyGraph(elements, width);

    // Allow the initial text and graph updates to reach a paint before revealing.
    window.requestAnimationFrame(function() {
      window.requestAnimationFrame(function() {
        if (!performanceStatsPendingFirstReveal || performanceStatsStreamTerminated ||
            performanceStatsFirstRevealCompleted) return;
        performanceStatsInitialSnapshotReady = true;
        revealPerformanceStatsOverlayWhenReady();
      });
    });
  } catch (error) {
    console.warn('[messages.js] Unable to render initial performance statistics snapshot:', error);
  }
}

function handlePerformanceStatsHostLatencyMessage(message) {
  // Host latency is optional, but valid samples may arrive before the snapshot marker.
  var values = message.replace('HostLatencyMsg: ', '').split(',').map(function(value) {
    return value.trim() === '' ? NaN : Number(value);
  });
  if (values.length < 3 || !values.every(Number.isFinite)) return;

  var sample = {
    min: Math.max(0, values[0]),
    max: Math.max(0, values[1]),
    avg: Math.max(0, values[2])
  };

  if (!isPerformanceStatsOverlayVisible() && performanceStatsPendingFirstReveal) {
    if (!performanceStatsPendingSnapshot) performanceStatsPendingSnapshot = {};
    performanceStatsPendingSnapshot.hostLatency = sample;
    return;
  }
  if (!isPerformanceStatsOverlayVisible()) return;

  performanceStatsHostLatencyLatest = sample;
}

// Repeat the most recently reported values on regular graph ticks until another
// host sample arrives, producing continuous line series even for sparse updates.
function drawHostProcessingLatencyGraph(elements, width) {
  elements = elements || ensurePerformanceStatsOverlayElements();
  if (!elements) return;

  var canvas = elements.hostCanvas;
  // Canvas intrinsic dimensions must never feed back into the overlay's layout width.
  width = Number.isFinite(width) ? width : getPerformanceStatsOverlayCanvasWidth(elements);
  if (canvas.width !== width) canvas.width = width;
  if (canvas.height !== PERFORMANCE_STATS_GRAPH_HEIGHT) canvas.height = PERFORMANCE_STATS_GRAPH_HEIGHT;

  var context = canvas.getContext('2d');
  if (!context) return;

  var height = PERFORMANCE_STATS_GRAPH_HEIGHT;
  context.clearRect(0, 0, width, height);
  context.textBaseline = 'middle';
  context.font = '12px sans-serif';
  context.fillStyle = 'rgba(255,255,255,0.95)';
  var graphTitle = t('Host processing latency (ms)');
  context.fillText(graphTitle, 4, 9);

  var legendX = 4 + context.measureText(graphTitle).width + 14;
  PERFORMANCE_STATS_HOST_GRAPH_SERIES.forEach(function(item) {
    var label = t(item.label);
    context.fillStyle = item.color;
    context.fillRect(legendX, 5, 8, 8);
    context.fillStyle = 'rgba(255,255,255,0.92)';
    context.fillText(label, legendX + 12, 9);
    legendX += 22 + context.measureText(label).width;
  });

  var maxLatencyValues = performanceStatsHostLatencySortValues;
  maxLatencyValues.length = 0;
  for (var latencyIndex = 0; latencyIndex < performanceStatsGraphSamples.length; latencyIndex++) {
    var hostLatency = performanceStatsGraphSamples[latencyIndex].hostLatency;
    if (hostLatency && Number.isFinite(hostLatency.max)) {
      maxLatencyValues.push(hostLatency.max);
    }
  }
  maxLatencyValues.sort(comparePerformanceStatsNumbers);
  var percentileIndex = Math.max(0, Math.ceil(maxLatencyValues.length * 0.95) - 1);
  var percentileLatency = maxLatencyValues.length ? maxLatencyValues[percentileIndex] : 0;
  var scaleMaximum = Math.max(5, Math.ceil((percentileLatency * 1.2) / 5) * 5);

  var plotLeft = 34;
  var plotRight = width - 4;
  var plotTop = 35;
  var plotBottom = 149;
  var plotHeight = plotBottom - plotTop;
  var plotWidth = Math.max(1, plotRight - plotLeft);
  var midpointLatency = Math.round(scaleMaximum / 2);

  context.font = '10px sans-serif';
  context.fillStyle = 'rgba(255,255,255,0.85)';
  context.fillText(String(scaleMaximum), 2, plotTop);
  context.fillText(String(midpointLatency), 8, plotTop + plotHeight / 2);
  context.fillText('0', 14, plotBottom);

  context.strokeStyle = 'rgba(255,255,255,0.20)';
  context.lineWidth = 1;
  [plotTop + 0.5, plotTop + plotHeight / 2 + 0.5, plotBottom + 0.5].forEach(function(y) {
    context.beginPath();
    context.moveTo(plotLeft, y);
    context.lineTo(plotRight, y);
    context.stroke();
  });

  var slotWidth = plotWidth / PERFORMANCE_STATS_GRAPH_SECONDS;
  var firstSlot = PERFORMANCE_STATS_GRAPH_SECONDS - performanceStatsGraphSamples.length;

  PERFORMANCE_STATS_HOST_GRAPH_SERIES.forEach(function(series) {
    context.beginPath();
    context.strokeStyle = series.color;
    context.lineWidth = 2;
    var hasPreviousPoint = false;

    performanceStatsGraphSamples.forEach(function(sample, index) {
      if (!sample.hostLatency || !Number.isFinite(sample.hostLatency[series.key])) {
        hasPreviousPoint = false;
        return;
      }

      var value = Math.max(0, Math.min(scaleMaximum, sample.hostLatency[series.key]));
      var x = plotLeft + (firstSlot + index + 0.5) * slotWidth;
      var y = plotBottom - (value / scaleMaximum) * plotHeight;
      if (hasPreviousPoint) {
        context.lineTo(x, y);
      } else {
        context.moveTo(x, y);
      }
      hasPreviousPoint = true;
    });

    context.stroke();
  });
}

function drawCaptureTimingLatencyGraph(elements, width) {
  elements = elements || ensurePerformanceStatsOverlayElements();
  if (!elements) return;

  var canvas = elements.captureCanvas;
  var waiting = elements.captureWaiting;
  if (performanceStatsCaptureTimingPresentationState === 'unsupported') return;
  if (performanceStatsCaptureTimingSupported === null) return;
  if (performanceStatsCaptureTimingSupported !== true) {
    setPerformanceStatsElementDisplay(canvas, 'none');
    setPerformanceStatsElementDisplay(waiting, 'none');
    performanceStatsCaptureTimingPresentationState = 'unsupported';
    return;
  }

  // Visibility is determined by the host capability announced in session info,
  // not by the arrival of the first measurement. Keep the graph in the layout
  // from the initial reveal and populate its series when samples become available.
  setPerformanceStatsElementDisplay(waiting, 'none');
  setPerformanceStatsElementDisplay(canvas, 'block');
  performanceStatsCaptureTimingPresentationState = 'ready';

  // Canvas intrinsic dimensions must never feed back into the overlay's layout width.
  width = Number.isFinite(width) ? width : getPerformanceStatsOverlayCanvasWidth(elements);
  if (canvas.width !== width) canvas.width = width;
  if (canvas.height !== PERFORMANCE_STATS_CAPTURE_GRAPH_HEIGHT) canvas.height = PERFORMANCE_STATS_CAPTURE_GRAPH_HEIGHT;

  var context = canvas.getContext('2d');
  if (!context) return;
  context.clearRect(0, 0, width, PERFORMANCE_STATS_CAPTURE_GRAPH_HEIGHT);
  context.textBaseline = 'middle';
  context.font = '12px sans-serif';
  context.fillStyle = 'rgba(255,255,255,0.95)';
  context.fillText(t('Host-client latency'), 4, 9);

  var scaleMaximum = Number.isFinite(performanceStatsCaptureTimingLatest)
    ? Math.max(5, Math.ceil((performanceStatsCaptureTimingLatest * 1.2) / 5) * 5)
    : 5;

  var plotLeft = 34;
  var plotRight = width - 4;
  var plotTop = 24;
  var plotBottom = 69;
  var plotHeight = plotBottom - plotTop;
  var plotWidth = Math.max(1, plotRight - plotLeft);
  var midpointLatency = Math.round(scaleMaximum / 2);

  context.font = '10px sans-serif';
  context.fillStyle = 'rgba(255,255,255,0.85)';
  context.fillText(String(scaleMaximum), 2, plotTop);
  context.fillText(String(midpointLatency), 8, plotTop + plotHeight / 2);
  context.fillText('0', 14, plotBottom);
  // Keep the labelled scale sparse, with two additional unlabelled guides.
  context.strokeStyle = 'rgba(53,200,121,0.20)';
  context.lineWidth = 1;
  [0, 0.25, 0.5, 0.75, 1].forEach(function(fraction) {
    var y = plotTop + plotHeight * fraction + 0.5;
    context.beginPath();
    context.moveTo(plotLeft, y);
    context.lineTo(plotRight, y);
    context.stroke();
  });

  var slotWidth = plotWidth / PERFORMANCE_STATS_GRAPH_SECONDS;
  var firstSlot = PERFORMANCE_STATS_GRAPH_SECONDS - performanceStatsGraphSamples.length;

  context.beginPath();
  context.strokeStyle = '#35c879';
  context.lineWidth = 2;
  context.lineJoin = 'round';
  context.lineCap = 'round';
  var hasPreviousPoint = false;
  var previousX = 0;
  var previousY = 0;
  for (var pointIndex = 0; pointIndex < performanceStatsGraphSamples.length; pointIndex++) {
    var captureSample = performanceStatsGraphSamples[pointIndex];
    if (!captureSample.captureTiming || !Number.isFinite(captureSample.captureTiming.value)) continue;
    var captureValue = Math.max(0, Math.min(scaleMaximum, captureSample.captureTiming.value));
    var currentX = plotLeft + (firstSlot + pointIndex + 0.5) * slotWidth;
    var currentY = plotBottom - (captureValue / scaleMaximum) * plotHeight;
    if (!hasPreviousPoint) {
      context.moveTo(currentX, currentY);
      hasPreviousPoint = true;
    } else {
      var midpointX = (previousX + currentX) / 2;
      var midpointY = (previousY + currentY) / 2;
      context.quadraticCurveTo(previousX, previousY, midpointX, midpointY);
    }
    previousX = currentX;
    previousY = currentY;
  }
  if (hasPreviousPoint) context.lineTo(previousX, previousY);
  context.stroke();
}


function updatePerformanceStatsCaptureTimingRow(textElement) {
  var elements = performanceStatsOverlayElements;
  if (!elements || (textElement && elements.text !== textElement) ||
      !performanceStatsPresentationInitialized) return;

  // Decide row presence once, with the initial presentation. Later samples may
  // update its value, but a late capability result cannot change panel height.
  if (!performanceStatsCaptureTimingRowPresentationInitialized) {
    performanceStatsCaptureTimingRowPresentationInitialized = true;
    performanceStatsCaptureTimingRowVisible = performanceStatsCaptureTimingSupported === true;
    setPerformanceStatsElementDisplay(elements.captureTimingRow,
      performanceStatsCaptureTimingRowVisible ? '' : 'none');
  }
  if (performanceStatsCaptureTimingRowVisible) {
    setPerformanceStatsTextNode(elements.captureTimingValueText,
      Number.isFinite(performanceStatsCaptureTimingLatest)
        ? String(Math.round(performanceStatsCaptureTimingLatest)) + ' ms'
        : '—');
  }
}

// Initialize row structure once. Later messages update value text nodes and
// the FEC severity class only; they never change row visibility or placement.
function renderPerformanceStatsText(textElement, text, sourceText) {
  var elements = performanceStatsOverlayElements;
  if (!elements || elements.text !== textElement) return;

  // A WMP fallback may become active before or after the first overlay render.
  // Always make the row reflect the codec currently submitted to ESPlusPlayer.
  if (window._activeStreamingEngine === 'ESPLUSPLAYER' &&
      window._esplusActiveAudioCodec) {
    var activeCodec = window._esplusActiveAudioCodec;
    var activeCodecLabel = activeCodec === 'AC3' ? 'AC-3' :
      (activeCodec === 'EAC3' ? 'E-AC-3' : activeCodec);
    if (/^(OPUS|AC-3|E-AC-3|PCM)$/.test(activeCodecLabel)) {
      var currentSourceLines = String(sourceText || '').split('\n');
      var currentTextLines = String(text || '').split('\n');
      for (var audioLineIndex = 0; audioLineIndex < currentSourceLines.length; audioLineIndex++) {
        if (currentSourceLines[audioLineIndex].indexOf('Audio stream:') !== 0) continue;
        currentSourceLines[audioLineIndex] = currentSourceLines[audioLineIndex]
          .replace(/^(Audio stream:\s*)(?:OPUS|AC-3|E-AC-3|PCM)(?=\||\s|$)/i, '$1' + activeCodecLabel);
        if (currentTextLines[audioLineIndex]) {
          currentTextLines[audioLineIndex] = currentTextLines[audioLineIndex]
            .replace(/^([^:]+:\s*)(?:OPUS|AC-3|E-AC-3|PCM)(?=\||\s|$)/i, '$1' + activeCodecLabel);
        }
        break;
      }
      sourceText = currentSourceLines.join('\n');
      text = currentTextLines.join('\n');
      if (typeof performanceStatsSessionInfoText === 'string') {
        performanceStatsSessionInfoText = performanceStatsSessionInfoText.replace(
          /(^Audio stream:\s*)(?:OPUS|AC-3|E-AC-3|PCM)(?=\||\s|$)/im,
          function(match, prefix) { return prefix + activeCodecLabel; }
        );
      }
    }
  }

  if (!performanceStatsPresentationInitialized &&
      window._activeStreamingEngine === 'ESPLUSPLAYER' &&
      window._esplusActiveAudioCodec && window._esplusActiveAudioInputCodec) {
    var activeOutputLabel = window._esplusActiveAudioCodec;
    var activeInputLabel = window._esplusActiveAudioInputCodec;
    var sourceRows = String(sourceText || '').split('\n')
      .filter(function(line) { return line.indexOf('Audio input:') !== 0; });
    var renderedRows = String(text || '').split('\n')
      .filter(function(line) { return line.indexOf(t('Audio input:')) !== 0; });
    if (activeInputLabel !== activeOutputLabel) {
      var audioRowIndex = sourceRows.findIndex(function(line) {
        return line.indexOf('Audio stream:') === 0;
      });
      if (audioRowIndex >= 0) {
        sourceRows.splice(audioRowIndex + 1, 0, 'Audio input: ' + activeInputLabel);
        renderedRows.splice(audioRowIndex + 1, 0, t('Audio input:') + ' ' + activeInputLabel);
      }
    }
    sourceText = sourceRows.join('\n');
    text = renderedRows.join('\n');
    performanceStatsSessionInfoText = sourceText;
  }

  var initializeLayout = !performanceStatsPresentationInitialized;
  var sourceLines = String(sourceText || '').split('\n');

  if (initializeLayout) {
    var videoLine = sourceLines.filter(function(line) { return line.indexOf('Video stream:') === 0; })[0] || '';
    var audioLine = sourceLines.filter(function(line) { return line.indexOf('Audio stream:') === 0; })[0] || '';
    var decoderLine = sourceLines.filter(function(line) { return line.indexOf('Decoding mode:') === 0; })[0] || '';
    setPerformanceStatsPill('h264', /H\.?264/i.test(videoLine));
    setPerformanceStatsPill('hevc', /HEVC|H\.?265/i.test(videoLine));
    setPerformanceStatsPill('av1', /AV1/i.test(videoLine));
    setPerformanceStatsPill('hdr', /HDR/i.test(videoLine));
    setPerformanceStatsPill('harddec', /Decoding mode:\s*Hardware/i.test(decoderLine));
    setPerformanceStatsPill('softdec', /Decoding mode:\s*Software/i.test(decoderLine));
    var audioCodec = audioLine.match(/Audio stream:\s*(OPUS|AC-3|E-AC-3|PCM)/i);
    var audioLayout = audioLine.match(/\((Stereo|5\.1|7\.1)(?:,\s*\d+\s*channels?)(?:,\s*[\d.]+\s*kbps)?\)/i);
    if (audioCodec) {
      var codec = audioCodec[1].toUpperCase();
      setPerformanceStatsPill('opus', codec === 'OPUS');
      setPerformanceStatsPill('dd', codec === 'AC-3');
      setPerformanceStatsPill('ddplus', codec === 'E-AC-3');
      setPerformanceStatsPill('pcm', codec === 'PCM');
    }
    if (audioLayout) {
      setPerformanceStatsPill('stereo', audioLayout[1] === 'Stereo');
      setPerformanceStatsPill('51', audioLayout[1] === '5.1');
      setPerformanceStatsPill('71', audioLayout[1] === '7.1');
    }
    var hardware = /\[\s*Hardware\s*\]/i.test(audioLine);
    var software = /\[\s*Software\s*\]/i.test(audioLine);
    setPerformanceStatsPill('harddec', hardware);
    setPerformanceStatsPill('softdec', !hardware && software);
  }

  var lines = String(text || '').split('\n');
  var rows = elements.textRows;
  for (var i = 0; i < rows.length; i++) {
    var slot = rows[i];
    var line = i < lines.length ? lines[i] : '';
    var sourceLine = sourceLines[i] || '';
    if (initializeLayout) {
      if (!line) {
        slot.kind = 'empty';
        slot.hasLabel = false;
        slot.valueStart = 0;
        setPerformanceStatsElementDisplay(slot.separator, 'none');
        setPerformanceStatsElementDisplay(slot.row, 'none');
        continue;
      }
      setPerformanceStatsElementDisplay(slot.separator,
        sourceLine.indexOf('Frames missing from stream:') === 0 ? '' : 'none');
      setPerformanceStatsElementDisplay(slot.row, '');
      var initialColon = line.indexOf(':');
      slot.hasLabel = initialColon > 0;
      slot.valueStart = initialColon + 1;
      slot.kind = sourceLine.indexOf('Audio FEC:') === 0 ? 'fec' :
        (sourceLine.indexOf('Audio stream:') === 0 ? 'audio' :
          (sourceLine.indexOf('Audio input:') === 0 ? 'audioInput' :
            (sourceLine.indexOf('Video stream:') === 0 ? 'video' : 'other')));
      var initialClass = slot.hasLabel ? 'performance-stats-row' : 'performance-stats-message';
      setPerformanceStatsElementDisplay(slot.label, slot.hasLabel ? '' : 'none');
      slot.row.className = initialClass;
      setPerformanceStatsTextNode(slot.labelText, slot.hasLabel ? line.slice(0, initialColon + 1) : '');
    } else if (!line) {
      continue;
    }

    var hasLabel = slot.hasLabel === true;
    var valueText = hasLabel ? line.slice(slot.valueStart).trim() : line;

    var fec = slot.kind === 'fec'
      ? sourceLine.match(/^Audio FEC: (\d+) recovered · (\d+) failed · (\d+) out-of-order$/)
      : null;
    if (fec) {
      var recovered = Number(fec[1]), failed = Number(fec[2]), outOfOrder = Number(fec[3]);
      var severity = failed > 0 ? 'critical' : (recovered > 0 || outOfOrder > 0 ? 'warning' : 'normal');
      if (slot.row.getAttribute('data-fec-severity') !== severity) {
        ['normal', 'warning', 'critical'].forEach(function(name) {
          slot.row.classList.remove('performance-stats-audio-fec--' + name);
        });
        slot.row.classList.add('performance-stats-audio-fec');
        slot.row.classList.add('performance-stats-audio-fec--' + severity);
        slot.row.setAttribute('data-fec-severity', severity);
      }
    }

    setPerformanceStatsTextNode(slot.prefixText, valueText);
    setPerformanceStatsTextNode(slot.middleText, '');
    setPerformanceStatsTextNode(slot.suffixText, '');

    if (slot.kind === 'audio') {
      var token = valueText.match(/^(\S+)([\s\S]*)$/);
      var marker = token && token[1].match(/\|HQ(G)?$/);
      var hasHq = !!marker;
      var confirmed = !!(marker && marker[1] === 'G');
      if (hasHq) valueText = token[1].replace(/\|HQG?$/, '') + token[2];
      // WMP/ESPlusPlayer does not expose an effective decoder-mode property.
      // Leave the mode absent rather than inferring Hardware from the lack of a label.
      var modeMatch = valueText.match(/\[(Hardware|Software)\]/);
      var modeStart = modeMatch ? modeMatch.index : -1;
      var prefix = modeStart >= 0 ? valueText.slice(0, modeStart) : valueText;
      var suffix = modeStart >= 0 ? valueText.slice(modeStart + modeMatch[0].length) : '';
      var prefixToken = prefix.match(/^(\S+)([\s\S]*)$/);
      if (hasHq && prefixToken) {
        setPerformanceStatsTextNode(slot.prefixText, prefixToken[1]);
        setPerformanceStatsTextNode(slot.middleText, prefixToken[2]);
        if (initializeLayout) {
          var hqClass = 'performance-stats-audio-hq' + (confirmed ? ' performance-stats-audio-hq--confirmed' : '');
          slot.hq.className = hqClass;
          setPerformanceStatsElementDisplay(slot.hq, '');
        }
      } else {
        setPerformanceStatsTextNode(slot.prefixText, prefix);
      }
      if (modeMatch) {
        var mode = modeMatch[1];
        if (initializeLayout) {
          var iconClass = 'material-icons performance-stats-audio-mode-icon performance-stats-audio-mode-icon--' + mode.toLowerCase();
          slot.modeIcon.className = iconClass;
          setPerformanceStatsElementDisplay(slot.modeGroup, 'inline-block');
        }
        var iconText = mode === 'Hardware' ? 'check_circle' : 'error';
        setPerformanceStatsTextNode(slot.modeIconText, iconText);
        setPerformanceStatsTextNode(slot.modeText, ' ' + mode + ']');
        setPerformanceStatsTextNode(slot.suffixText, suffix);
      }
    } else if (slot.kind === 'video') {
      var hdrIndex = valueText.indexOf('HDR');
      if (hdrIndex >= 0) {
        setPerformanceStatsTextNode(slot.prefixText, valueText.slice(0, hdrIndex));
        if (initializeLayout) setPerformanceStatsElementDisplay(slot.hdr, 'inline');
        setPerformanceStatsTextNode(slot.suffixText, valueText.slice(hdrIndex + 3));
      }
    }
  }
  if (initializeLayout) performanceStatsPresentationInitialized = true;
  updatePerformanceStatsCaptureTimingRow(textElement);
}
function beginPerformanceStatsStream() {
  performanceStatsStreamTerminated = false;
  resetPerformanceStatsPills();
  performanceStatsEnabled = false;
  performanceStatsInitialPreference = null;
  performanceStatsCollectionRequested = false;
  window._slowOpusDecoderActive = false;
  window._confirmedGameMode = false;
  performanceStatsPresentationInitialized = false;
  performanceStatsFirstRevealCompleted = false;
  performanceStatsOverlayVisible = false;
  performanceStatsNetworkLookupStarted = false;
  performanceStatsNetworkStatusReady = false;
  performanceStatsGameModeStatusReady = false;
  performanceStatsSlowOpusStatusReady = false;
  var slowOpusIndicator = document.querySelector('#performance-stats .performance-stats-slow-opus');
  if (slowOpusIndicator) slowOpusIndicator.style.display = 'none';
  resetPerformanceStatsGraph();
}

function replaceKnownWolErrorLabels(text) {
  const wolErrorLabels = [
    'Invalid MAC address format',
    'Invalid MAC address: default zero MAC address not allowed',
    'Failed to create socket',
    'Failed to enable broadcast',
    'Failed to send magic packet to MAC address',
    'Failed to send IPv6 magic packet to MAC address',
    'Unknown error'
  ];

  const translatedWolErrorLabels = [
    t('Invalid MAC address format'),
    t('Invalid MAC address: default zero MAC address not allowed'),
    t('Failed to create socket'),
    t('Failed to enable broadcast'),
    t('Failed to send magic packet to MAC address'),
    t('Failed to send IPv6 magic packet to MAC address'),
    t('Unknown error')
  ];

  let translated = text;
  wolErrorLabels.forEach((label, i) => {
    const escapedLabel = label.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
    translated = translated.replace(new RegExp(escapedLabel, 'gi'), translatedWolErrorLabels[i]);
  });

  return translated;
}

function translateBackendMessage(text) {
  const normalized = normalizeBackendMessageText(text);

  let translated = t(normalized);
  translated = replaceKnownStageLabels(translated);
  translated = replaceKnownStatsLabels(translated);

  return translated;
}

/**
 * var sendMessage - Sends a message with arguments to the Wasm module
 *
 * @param  {String} method A named method
 * @param  {(String|Array)} params An array of options or a single string
 * @return {void}        The Wasm module calls back through the handleMessage method
 */
var _httpLock = Promise.resolve();
// The pairing request waiting in the JS queue, if any, so that canceling can keep it from starting
var _queuedPairing = null;

var sendMessage = function(method, params) {
  if (SyncFunctions[method]) {
    if (method === 'startRequest') {
      // A new session has not crossed the startup success boundary yet.
      window._streamTransitionHiddenForSession = false;
      streamTerminationTransitionActive = false;
      h264TrackRejectionClosingMessage = null;
      videoTrackNotSupportedClosingMessage = null;
      audioTrackNotSupportedClosingMessage = null;
      pendingStreamDialogMessage = null;
      pendingStreamApiMessage = null;
      pendingMediaPipelineErrorMessage = null;
      pendingMediaPipelineApiMessage = null;
      pendingVideoTrackCloseErrorMessage = null;
      pendingVideoTrackCloseApiMessage = null;
      pendingMediaPipelineStopRequested = false;
    }
    // Starting a request resets the cancel flag in C++, so a canceled pairing request
    // that is still waiting in the JS queue must not start afterwards
    if (method === 'cancelRequest' && _queuedPairing) {
      _queuedPairing.canceled = true;
    }
    return new Promise(function(resolve, reject) {
      const ret = SyncFunctions[method](...params);
      if (ret.type === "resolve") {
        resolve(ret.ret);
      } else {
        reject(ret.ret);
      }
    });
  } else if (method === 'openUrl') {
    // We MUST enforce the timeout in JavaScript because Emscripten's libcurl wrapper
    // completely ignores native timeouts (e.g., CURLOPT_CONNECTTIMEOUT) and relies on
    // the browser's native XHR timeout, which can take up to 1 minute.
    var timeout_ms = params[3] || 0;

    return new Promise(function(resolve, reject) {
      _httpLock = _httpLock.catch(function() {}).then(function() {
        return new Promise(function(innerResolve, innerReject) {
          var isFinished = false;
          var timeoutId = null;
          var url = params[0];

          if (timeout_ms > 0) {
            timeoutId = setTimeout(function() {
              if (!isFinished) {
                isFinished = true;
                console.warn('%c[messages.js, sendMessage]', 'color: gray;', 'Warning: HTTPS request timed out, canceling C++ HTTP request for URL:', url);
                SyncFunctions['cancelRequest']();
                reject(-1); // GS_FAILED
                innerResolve();
              }
            }, timeout_ms);
          }

          const id = callbacks_ids++;
          callbacks[id] = {
            'resolve': function(msg) {
              if (!isFinished) {
                isFinished = true;
                if (timeoutId) clearTimeout(timeoutId);
                resolve(msg);
              }
              innerResolve();
            },
            'reject': function(err) {
              if (!isFinished) {
                isFinished = true;
                if (timeoutId) clearTimeout(timeoutId);
                reject(err);
              }
              innerResolve();
            }
          };

          AsyncFunctions['openUrl'](id, ...params);
        });
      });
    });
  } else if (method === 'pair') {
    // Pairing runs on the same C++ HTTP thread as openUrl and waits until the PIN is entered on the host,
    // so it must wait in the same JS queue. Otherwise an openUrl request queued behind it would time out
    // and its cancelRequest would abort the pairing request instead.
    var pairing = { canceled: false };
    _queuedPairing = pairing;

    return new Promise(function(resolve, reject) {
      _httpLock = _httpLock.catch(function() {}).then(function() {
        if (_queuedPairing === pairing) {
          _queuedPairing = null;
        }
        // Don't start a pairing request that was canceled while it was waiting in the queue
        if (pairing.canceled) {
          reject(-1); // GS_FAILED
          return;
        }

        return new Promise(function(innerResolve, innerReject) {
          const id = callbacks_ids++;
          callbacks[id] = {
            'resolve': function(msg) {
              resolve(msg);
              innerResolve(); // Unlock the JS queue
            },
            'reject': function(err) {
              reject(err);
              innerResolve(); // Unlock the JS queue
            }
          };

          AsyncFunctions['pair'](id, ...params);
        });
      });
    });
  } else {
    return new Promise(function(resolve, reject) {
      const id = callbacks_ids++;
      callbacks[id] = {
        'resolve': resolve,
        'reject': reject
      };

      AsyncFunctions[method](id, ...params);
    });
  }
}

var handlePromiseMessage = function(callbackId, type, msg) {
  callbacks[callbackId][type](msg);
  delete callbacks[callbackId];
}

/**
 * handleMessage - Handles messages from the Wasm module
 *
 * @param  {Object} msg An object given by the Wasm module
 * @return {void}
 */
function handleMessage(msg) {
  // Avoid console I/O for recurring statistics messages, especially when their overlay is hidden.
  if (msg.indexOf('StatMsg: ') !== 0 &&
      msg.indexOf('StatsSessionInfoMsg: ') !== 0 &&
      msg.indexOf('GraphMsg: ') !== 0 &&
      msg.indexOf('HostLatencyMsg: ') !== 0 &&
      msg.indexOf('ProgressMsg: ') !== 0 &&
      msg.indexOf('StatsSnapshotMsg: ') !== 0) {
    console.log('%c[messages.js, handleMessage]', 'color: gray;', 'Message data: ', msg);
  }
  // Native callbacks may already be queued when the stream stops. They must not
  // overwrite the new closing title/status once termination has begun.
  if (streamTerminationTransitionActive &&
      /^(?:ProgressMsg: |TransientMsg: |DialogMsg: |MediaPipelineErrorMsg: |VideoTrackCloseErrorMsg: |H264TrackRejectedMsg: |VideoTrackNotSupportedMsg: |VideoTrackConfigInvalidMsg: |AudioTrackNotSupportedMsg: |AudioTrackAddFailedMsg: |VideoTrackAddFailedMsg: )/.test(String(msg))) {
    return;
  }

  // If it's a recognized event, notify the appropriate function
  if (msg.indexOf('streamTerminated: ') === 0) {
    // Prevent a delayed WMP profile callback from restarting Ambilight after
    // this stream has already entered teardown.
    window._streamConnectionEstablished = false;
    window._ambilightColorProfile = null;
    window._ambilightStreamStartRequested = false;
    // Lock and reset the transition immediately, before teardown work or any
    // callback can expose stale startup text from the previous session.
    streamTerminationTransitionActive = true;
    var errorCode = parseInt(msg.replace('streamTerminated: ', ''));
    var streamRemoteAppLaunchRequestedAtTermination = window._remoteStreamAppLaunchRequested === true;
    // Preserve the phase-1/phase-2 boundary before resetting per-session state.
    var streamTransitionWasHiddenAtTermination = window._streamTransitionHiddenForSession === true;
    var manualStreamStopAtTermination = window._manualStreamStopRequested === true;
    window._streamTransitionHiddenForSession = false;
    window._remoteStreamAppLaunchRequested = false;
    var initialClosingAppName = window._activeStreamAppName || t('Apps');
    $('#loadingSpinnerTitle').text(t('Closing %1$s...', initialClosingAppName));
    $('#loadingSpinnerMessage').empty();
    var engineState = window.getStreamingEngineState();
    engineState.confirmed = false;
    engineState.videoReady = false;
    window._activeStreamingEngineConfirmed = false;
    // Reset the native gamepad's local mouse mode even if polling has already
    // stopped; it must never leak into the next streaming session.
    if (window._activeStreamingEngine !== 'ESPLUSPLAYER' &&
        typeof Module !== 'undefined' &&
        typeof Module._resetGamepadMouseEmulation === 'function') {
      Module._resetGamepadMouseEmulation();
    }
    window._esplusActiveAudioCodec = null;
    if (typeof clearStreamStartupWatchdog === 'function') clearStreamStartupWatchdog();
    // Stop encryption-status polling for every termination path, including negotiation failures.
    stopStreamEncryptionStatusPolling();
    // Hide and lock the overlay before painting the direct-launch closing status.
    // Also cover unsolicited native termination and the EMSS callback path.
    hidePerformanceStatsForStreamTermination();

    // Close the Stream Menu if it is open
    closeStreamMenuDialog(false);
    // Release the audio scheduler of the Web Audio backend, which is a no-op for the EMSS backend
    stopAudioScheduler();
    // Diagnostic overlays were hidden and locked at the start of stream termination.
    // Remove the video stream now
    $('#listener').removeClass('fullscreen');
    $('body').css('backgroundColor', '#282C38');
    var streamH264TrackRejectionMessage = h264TrackRejectionClosingMessage;
    var streamVideoTrackNotSupportedMessage = videoTrackNotSupportedClosingMessage;
    var streamAudioTrackNotSupportedMessage = audioTrackNotSupportedClosingMessage;
    var streamVideoTrackAddApiMessage = videoTrackAddApiMessage;
    var streamAudioTrackAddApiMessage = audioTrackAddApiMessage;
    var streamDialogMessage = pendingStreamDialogMessage;
    var streamApiMessage = pendingStreamApiMessage;
    var streamMediaPipelineErrorMessage = pendingMediaPipelineErrorMessage;
    var streamMediaPipelineApiMessage = pendingMediaPipelineApiMessage;
    var streamVideoTrackCloseErrorMessage = pendingVideoTrackCloseErrorMessage;
    var streamVideoTrackCloseApiMessage = pendingVideoTrackCloseApiMessage;
    var hasESPlusPlayerStartupDiagnostic = typeof streamApiMessage === 'string' && /^ML-ERROR\b/.test(streamApiMessage);
    h264TrackRejectionClosingMessage = null;
    videoTrackNotSupportedClosingMessage = null;
    audioTrackNotSupportedClosingMessage = null;
    videoTrackAddApiMessage = null;
    audioTrackAddApiMessage = null;
    pendingStreamDialogMessage = null;
    pendingStreamApiMessage = null;
    pendingMediaPipelineErrorMessage = null;
    pendingMediaPipelineApiMessage = null;
    pendingVideoTrackCloseErrorMessage = null;
    pendingVideoTrackCloseApiMessage = null;

    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) {
      console.debug('[stream] Stream termination diagnostics', {
        streamingEngine: window._activeStreamingEngine || null,
        errorCode: errorCode,
        manualStopRequested: window._manualStreamStopRequested === true,
        streamApiMessage: streamApiMessage,
        streamDialogMessage: streamDialogMessage,
        mediaPipelineApiMessage: streamMediaPipelineApiMessage,
        videoTrackCloseApiMessage: streamVideoTrackCloseApiMessage,
        h264TrackRejection: streamH264TrackRejectionMessage,
        videoTrackNotSupported: streamVideoTrackNotSupportedMessage,
        audioTrackNotSupported: streamAudioTrackNotSupportedMessage
      });
    }

    // A startup watchdog already owns the visible error and recovery/exit sequence.
    // Ignore the native stop acknowledgement to prevent a second UI transition.
    if (window._streamStartupFailureHandled) {
      isInGame = false;
      return;
    }

    // A direct Smart Hub launch is a single-purpose session: never return to Moonlight's home UI.
    // The host app is closed for manual termination and pre-success startup failures, but
    // retained after unexpected errors once the transition has actually been hidden.
    if (window._directSmartHubLaunch) {
      // Reuse the shared transition layer for the closing status; never restore the home UI.
      resetStreamEncryptionStatus();
      var directHostName = window._activeStreamHostName || t('Host');
      var directAppName = window._activeStreamAppName || t('Apps');
      var directClosingMessage;
      switch (errorCode) {
        case 0:
          directClosingMessage = t('Streaming session with %1$s ended normally.', directHostName);
          break;
        case -100:
          directClosingMessage = t('No video packets were received.');
          break;
        case -101:
          directClosingMessage = t('Keyframes were lost.');
          break;
        case -102:
          directClosingMessage = t('The connection to %1$s ended unexpectedly.', directHostName);
          break;
        case -103:
          directClosingMessage = t('Protected (DRM) content on %1$s ended the session.', directHostName);
          break;
        case -104:
          directClosingMessage = t('An error occurred while processing the video stream from %1$s.', directHostName);
          break;
        case -200:
          directClosingMessage = t('The local device could not start the video stream.');
          break;
        case -201:
          directClosingMessage = streamVideoTrackNotSupportedMessage || t('An error occurred while creating the video track for streaming.');
          break;
        case -202:
          directClosingMessage = streamAudioTrackNotSupportedMessage || t('An error occurred while creating the audio track for streaming.');
          break;
        case -203:
          directClosingMessage = t('An error occurred while creating the audio track for streaming.');
          break;
        case -204:
          directClosingMessage = streamVideoTrackNotSupportedMessage || t('An error occurred while creating the video track for streaming.');
          break;
        case -300:
          directClosingMessage = t('The TV media player reported an error.');
          break;
        default:
          directClosingMessage = t('Connection to %1$s lost.', directHostName);
          break;
      }
      var closingTitle = document.getElementById('loadingSpinnerTitle');
      var closingMessage = document.getElementById('loadingSpinnerMessage');
      if (closingTitle) closingTitle.textContent = t('Closing %1$s...', directAppName);
      if (closingMessage) closingMessage.textContent = directClosingMessage;
      var directStreamHasError = errorCode !== 0 || !!streamMediaPipelineErrorMessage ||
        !!streamDialogMessage || !!streamH264TrackRejectionMessage ||
        !!streamVideoTrackNotSupportedMessage || !!streamAudioTrackNotSupportedMessage ||
        !!streamVideoTrackCloseErrorMessage;
      console.info('[stream]', 'Stream ended. Error code: ' + errorCode +
        (directStreamHasError ? ' — ' + directClosingMessage : ''));
      if (directStreamHasError) {
        // Smart Hub has no diagnostic dialog: keep every failure status concise.
        directClosingMessage = streamMediaPipelineErrorMessage
          ? t('The TV media player reported an error.')
          : (streamVideoTrackNotSupportedMessage || streamAudioTrackNotSupportedMessage || (streamH264TrackRejectionMessage
            ? t('The TV rejected the H.264 video configuration.')
            : ((streamDialogMessage || streamVideoTrackCloseErrorMessage)
              ? t('Unable to launch the selected app.')
              : directClosingMessage)));
      }
      var directQuitPreferenceEnabled = !!(window._directSmartHubStreamSettings &&
        window._directSmartHubStreamSettings.quitAppAfterDisconnect);
      var shouldQuitDirectHostApp = directQuitPreferenceEnabled && (
        manualStreamStopAtTermination ||
        (!streamTransitionWasHiddenAtTermination && directStreamHasError &&
          streamRemoteAppLaunchRequestedAtTermination) ||
        (!directStreamHasError && errorCode === 0)
      );
      var exitDirectLaunch = function() {
        try {
          // Reuse Moonlight's common exit path so the optional Ambilight service
          // receives shutdown before the Web application returns to Smart Hub.
          if (typeof exitApplication === 'function') exitApplication();
          else tizen.application.getCurrentApplication().exit();
        } catch (error) {
          console.error('%c[messages.js, handleMessage]', 'color: gray;', 'Could not exit after direct Smart Hub session ended:', error);
        }
      };
      var finishDirectLaunch = function() {
        // Keep the closing status visible long enough to be read before leaving Tizen.
        window.setTimeout(exitDirectLaunch, directStreamHasError ? 4500 : 3000);
      };

      var waitForDirectWmpTermination = function() {
        if (window._activeStreamingEngine !== 'ESPLUSPLAYER' ||
            !window.ESPlusPlayerTransport ||
            typeof window.ESPlusPlayerTransport.waitForTermination !== 'function') {
          finishDirectLaunch();
          return;
        }

        // stop_session acknowledges the request, but the native service and
        // supervisor must both disappear before Moonlight exits.
        try {
          withOperationTimeout(
            window.ESPlusPlayerTransport.waitForTermination(5000),
            6000,
            'WMP service shutdown'
          ).then(finishDirectLaunch, function(failedWmpShutdown) {
            console.error('%c[messages.js, handleMessage]', 'color: gray;', 'WMP service or supervisor did not terminate before direct Smart Hub exit:', failedWmpShutdown);
            finishDirectLaunch();
          });
        } catch (failedWmpShutdown) {
          console.error('%c[messages.js, handleMessage]', 'color: gray;', 'Could not wait for WMP service termination before direct Smart Hub exit:', failedWmpShutdown);
          finishDirectLaunch();
        }
      };

      var directWmpSessionReleaseStarted = false;
      var releaseDirectWmpSession = function() {
        if (directWmpSessionReleaseStarted) return;
        directWmpSessionReleaseStarted = true;

        if (window._activeStreamingEngine !== 'ESPLUSPLAYER' ||
            !window.ESPlusPlayerTransport ||
            typeof window.ESPlusPlayerTransport.releaseSession !== 'function') {
          waitForDirectWmpTermination();
          return;
        }

        // WMP defers its process exit for direct Smart Hub sessions until this
        // acknowledgement. The native side waits for the session worker and all
        // queued/in-flight native HTTP operations before scheduling its exit.
        try {
          window.ESPlusPlayerTransport.releaseSession().then(waitForDirectWmpTermination, function(releaseError) {
            console.error('%c[messages.js, handleMessage]', 'color: gray;', 'Could not release the deferred WMP session shutdown:', releaseError);
            waitForDirectWmpTermination();
          });
        } catch (releaseError) {
          console.error('%c[messages.js, handleMessage]', 'color: gray;', 'Could not start the deferred WMP session release:', releaseError);
          waitForDirectWmpTermination();
        }
      };

      var showDirectClosingTransition = function() {
        if (shouldQuitDirectHostApp && window.api && typeof window.api.quitApp === 'function') {
          var quitRequest;
          try {
            // Dispatch /cancel through the native WMP HTTP client, then release
            // the session as soon as the request is queued. releaseSession()
            // drains queued/in-flight native HTTP work before WMP exits; do not
            // wait for the host response or a follow-up /serverinfo request.
            quitRequest = window.api.quitApp(releaseDirectWmpSession, true);
          } catch (failedQuitApp) {
            console.error('%c[messages.js, handleMessage]', 'color: gray;', 'Could not start host app shutdown after direct Smart Hub session:', failedQuitApp);
            releaseDirectWmpSession();
            return;
          }

          Promise.resolve(quitRequest).catch(function(failedQuitApp) {
            console.error('%c[messages.js, handleMessage]', 'color: gray;', 'Host app shutdown request failed during direct Smart Hub session termination:', failedQuitApp);
            releaseDirectWmpSession();
          });
        } else {
          releaseDirectWmpSession();
        }
      };

      if (typeof showStreamTransitionBackground === 'function') {
        showStreamTransitionBackground(showDirectClosingTransition);
      } else {
        var directTransitionLayer = document.getElementById('stream-transition-layer');
        if (directTransitionLayer) directTransitionLayer.style.display = 'block';
        showDirectClosingTransition();
      }
      return;
    }

    logStreamTerminationRecovery('termination received', {errorCode: errorCode, engine: window._activeStreamingEngine || null});

    // Standard Moonlight launches retain the Apps UI lock until recovery has completed.
    // This also prevents the manual Quit App action from racing the recovery request.
    window._streamTerminationRecoveryInProgress = true;
    var quitRunningAppButton = document.getElementById('quitRunningAppBtn');
    if (quitRunningAppButton) quitRunningAppButton.disabled = true;
    if (typeof lockAppListInteraction === 'function') {
      lockAppListInteraction();
    }
    // Keep the transition on screen long enough for the shutdown status to be read.
    // The status content itself appears after a short reveal delay, so allow 3.5 s
    // from the start of the transition before beginning its fade-out.
    var streamTerminationTransitionShownAt = Date.now();
    var streamTerminationMinimumVisibleMs = 3500;

    // Classify the closing transition using only state and error codes already exposed to JavaScript.
    var manualStreamStopRequested = window._manualStreamStopRequested === true;
    window._manualStreamStopRequested = false;
    var hasStreamError = !manualStreamStopRequested && (errorCode !== 0 ||
      !!streamMediaPipelineErrorMessage || !!streamDialogMessage ||
      !!streamH264TrackRejectionMessage || !!streamVideoTrackNotSupportedMessage ||
      !!streamAudioTrackNotSupportedMessage || !!streamVideoTrackCloseErrorMessage);
    if (hasStreamError) streamTerminationMinimumVisibleMs = 0;
    var activeStreamAppName = window._activeStreamAppName || t('Apps');
    var activeStreamHostName = window._activeStreamHostName || (typeof api !== 'undefined' && api && api.hostname) || t('Host');
    var transitionStatusMessage;
    if (manualStreamStopRequested) {
      transitionStatusMessage = t('Stopping stream %1$s...', activeStreamAppName);
    } else {
      switch (errorCode) {
        case 0:
          transitionStatusMessage = t('Streaming session with %1$s ended normally.', activeStreamHostName);
          break;
        case -100:
          transitionStatusMessage = t('No video packets were received.');
          break;
        case -101:
          transitionStatusMessage = t('Keyframes were lost.');
          break;
        case -102:
          transitionStatusMessage = t('The connection to %1$s ended unexpectedly.', activeStreamHostName);
          break;
        case -103:
          transitionStatusMessage = t('Protected (DRM) content on %1$s ended the session.', activeStreamHostName);
          break;
        case -104:
          transitionStatusMessage = t('An error occurred while processing the video stream from %1$s.', activeStreamHostName);
          break;
        case -200:
          transitionStatusMessage = t('The local device could not start the video stream.');
          break;
        case -201:
          transitionStatusMessage = streamVideoTrackNotSupportedMessage || t('An error occurred while creating the video track for streaming.');
          break;
        case -202:
          transitionStatusMessage = streamAudioTrackNotSupportedMessage || t('An error occurred while creating the audio track for streaming.');
          break;
        case -203:
          transitionStatusMessage = t('An error occurred while creating the audio track for streaming.');
          break;
        case -204:
          transitionStatusMessage = streamVideoTrackNotSupportedMessage || t('An error occurred while creating the video track for streaming.');
          break;
        case -300:
          transitionStatusMessage = t('The TV media player reported an error.');
          break;
        default:
          transitionStatusMessage = window._activeStreamingEngine === 'ESPLUSPLAYER' && hasESPlusPlayerStartupDiagnostic
            ? t('Unable to launch the selected app.')
            : t('Connection to %1$s lost.', activeStreamHostName);
          break;
      }
    }

    if (hasStreamError && errorCode === 0) {
      transitionStatusMessage = streamMediaPipelineErrorMessage
        ? t('The TV media player reported an error.')
        : (streamVideoTrackNotSupportedMessage || streamAudioTrackNotSupportedMessage ||
          streamDialogMessage || streamH264TrackRejectionMessage || streamVideoTrackCloseErrorMessage ||
          t('Connection to %1$s lost.', activeStreamHostName));
    }

    var streamErrorDialogMessage = streamMediaPipelineErrorMessage ||
      streamVideoTrackNotSupportedMessage || streamAudioTrackNotSupportedMessage || streamDialogMessage ||
      streamH264TrackRejectionMessage || streamVideoTrackCloseErrorMessage ||
      (errorCode === -100
        ? t('The connection was interrupted because no video packets were received from the host during startup.')
        : (errorCode === -101
          ? t('The connection was interrupted because a keyframe was lost during reception. Video packets had arrived, but the client could not assemble a complete keyframe (IDR frame).')          : transitionStatusMessage));
    var streamErrorApiMessage = streamVideoTrackAddApiMessage || streamAudioTrackAddApiMessage ||
      streamMediaPipelineApiMessage || streamApiMessage || streamVideoTrackCloseApiMessage || null;
    // Keep the ESPlusPlayer engine and failing startup stage identifiable in the dialog,
    // while leaving the full ML-ERROR record exclusively in DEBUG_MODE logs.
    streamErrorApiMessage = formatESPlusPlayerStartupDiagnostic(streamErrorApiMessage);
    console.info('[stream]', 'Stream ended. Error code: ' + errorCode +
      (hasStreamError ? ' — ' + streamErrorDialogMessage : ''));
    if (typeof logStreamModeClosing === 'function') logStreamModeClosing();

    // Prepare the closing copy immediately before requesting the existing transition.
    // This replaces startup-phase text without changing when or how the transition appears.
    window._normalStreamVideoReady = false;
    var beginClosingOperations = function() {
      logStreamTerminationRecovery('closing transition visible');
      window.setTimeout(runClosingSequence, 0);
    };
    // Mirror Moonlight for Windows: quit the host app after graceful/manual disconnect
    // only. An unexpected connection failure must not terminate the host application.
    var persistedPreferences = window.configSummarySnapshot && window.configSummarySnapshot.preferences;
    var quitAfterDisconnect = persistedPreferences && (
      persistedPreferences.quitAppAfterDisconnect === true ||
      persistedPreferences.quitAppAfterDisconnect === 'true' ||
      persistedPreferences.quitAppAfterDisconnect === 1
    );
    // Close the remote app for explicit user stops, normal host-reported ends,
    // and errors before the initial stream transition has disappeared. Errors
    // after that success boundary must leave the remote app running.
    var isPreSuccessStartupFailure = hasStreamError && !streamTransitionWasHiddenAtTermination &&
      streamRemoteAppLaunchRequestedAtTermination;
    var shouldQuitHostApp = !!quitAfterDisconnect && (
      manualStreamStopRequested ||
      (errorCode === 0 && !hasStreamError) ||
      isPreSuccessStartupFailure
    );
    // All authorized requests run while the closing transition is visible.
    var shouldQuitHostAppDuringTransition = !!shouldQuitHostApp &&
      (!hasStreamError || isPreSuccessStartupFailure) &&
      activeStreamAppName !== t('Apps') && api && typeof api.quitApp === 'function';
    // Keep the original termination reason as the first closing status. Later
    // operations advance the same status line instead of replacing this message early.
    $('#loadingSpinnerTitle').text(t('Closing %1$s...', activeStreamAppName));
    $('#loadingSpinnerMessage').text(transitionStatusMessage);
    if (typeof showStreamTransitionBackground === "function") {
      showStreamTransitionBackground(beginClosingOperations, true);
    } else {
      var fallbackTransitionLayer = document.getElementById('stream-transition-layer');
      if (fallbackTransitionLayer) fallbackTransitionLayer.style.display = 'block';
      beginClosingOperations();
    }

    var returnToHostsAfterRecoveryFailure = function(failure) {
      console.error('%c[messages.js, handleMessage]', 'color: gray;', 'Could not restore the host app list after stream termination; returning to Hosts instead:', failure);

      // A failed app-list request must never leave the UI in fullscreen or with stream navigation active.
      if (typeof clearViewLoadingSnackbarTimer === "function") clearViewLoadingSnackbarTimer();
      if (window.isDialogOpen) {
        var openDialogs = document.querySelectorAll('dialog[open]');
        for (var dialogIndex = 0; dialogIndex < openDialogs.length; dialogIndex++) {
          try { closeUiDialog(openDialogs[dialogIndex]); } catch (error) {}
        }
        var quitAppOverlay = document.getElementById('quitAppDialogOverlay');
        if (quitAppOverlay) fadeOutUiElement(quitAppOverlay);
        window.isDialogOpen = false;
      }

      // Clear the recovery state and lock before restoring Hosts.
      window._streamTerminationRecoveryInProgress = false;
      var quitButtonAfterFailure = document.getElementById('quitRunningAppBtn');
      if (quitButtonAfterFailure) quitButtonAfterFailure.disabled = false;
      if (typeof unlockAppListInteraction === 'function') unlockAppListInteraction();
      // Complete stream teardown before restoring Hosts, then restart host polling there.
      if (typeof finishAppsModeAfterStreamTransition === 'function') {
        finishAppsModeAfterStreamTransition();
      }
      // Mark the stream as terminated, then explicitly resume host polling.
      isInGame = false;
      if (typeof startPollingHosts === 'function') {
        startPollingHosts();
      }
      // Restore the Hosts screen and keep the ambient background stopped.
      showHostsMode(true);
      $('#host-grid').stop(true, true).show();
      $('#game-grid').stop(true, true).hide();
      $('#settings-list').hide();
      $('#main-content').removeClass('fullscreen');
      $('#listener').removeClass('fullscreen');
      $('body').css('backgroundColor', '#282C38');
      Navigation.change(Views.Hosts);
      Navigation.start();
      Navigation.switch();

      // Reactivate the selected ambient background immediately before the transition
      // fades out, so it is already running when the Hosts UI is revealed.
      updateAmbientBackgroundActivation(true);
      if (typeof hideStreamTransitionBackground === "function") {
        hideStreamTransitionBackground();
      } else {
        var failedRecoveryLayer = document.getElementById('stream-transition-layer');
        if (failedRecoveryLayer) failedRecoveryLayer.style.display = 'none';
      }
      snackbarLogLong(t('Could not load apps from the host. Returning to the main list.'));
    };

    var refreshHostAndReturnToApps = function() {
      // The Apps grid remains locked during recovery. The caller has already waited
      // at least 200 ms after the closing transition disappeared, so feedback can now
      // appear without the normal 1-second delay.
      snackbarLogPersistent('Loading Apps...');
      // Refreshing server info is useful, but failure must not prevent recovery.
      Promise.resolve().then(function() {
        return withOperationTimeout(api.refreshServerInfo(), 15000, 'Host information refresh after streaming');
      }).catch(function(failedRefreshInfo) {
        console.error('%c[messages.js, handleMessage]', 'color: gray;', 'Error: Failed to refresh server info:', failedRefreshInfo);
      }).then(function() {
        // Re-fetch the host's app list and rebuild the Apps grid so both the available apps
        // and the current-game highlighting reflect the host's state after the stream.
        // showApps keeps the interaction lock in place until the refreshed list is rendered.
        var appListOperation = { cancelled: false };
        return withOperationTimeout(showApps(api, {
          forceRefreshAppList: true,
          showLoadingSnackbarImmediately: true,
          operationToken: appListOperation
        }), 10000, 'Application list recovery', function() {
          appListOperation.cancel();
        }).then(function() {
          // Stream termination acquired this lock before recovery began. showApps()
          // does not own a lock that was already held, so release it explicitly
          // only after the refreshed Apps list has been rendered successfully.
          if (typeof unlockAppListInteraction === 'function') {
            unlockAppListInteraction();
          }
          Navigation.switch();
          if (!window.isDialogOpen) {
            // A direct Smart Hub launch starts with Hosts as the only stack entry.
            // Push Apps in that case so showHostsMode() can pop back to Hosts.
            // Normal launches already have Apps pushed above Hosts; replace that
            // entry instead of creating a duplicate Apps view.
            if (Navigation.isActive(Views.Hosts)) {
              Navigation.push(Views.Apps);
            } else {
              Navigation.change(Views.Apps);
            }
          }
          // Hide the complete transition layer, then stop the background animation 100 ms later.
          if (typeof hideStreamTransitionBackground === "function") {
            hideStreamTransitionBackground();
          } else {
            var returnedToAppsLayer = document.getElementById('stream-transition-layer');
            if (returnedToAppsLayer) returnedToAppsLayer.style.display = 'none';
          }
          // Only resume ordinary UI actions after the refreshed Apps list is rendered.
          if (typeof finishAppsModeAfterStreamTransition === 'function') {
            finishAppsModeAfterStreamTransition();
          }
          // Resume other hosts now. The selected host remains paused until showApps()
          // finishes its box art downloads and restarts that host's background polling.
          if (typeof startPollingHosts === 'function') {
            startPollingHosts(api);
          }
          window._streamTerminationRecoveryInProgress = false;
          var quitButtonAfterRecovery = document.getElementById('quitRunningAppBtn');
          if (quitButtonAfterRecovery) quitButtonAfterRecovery.disabled = false;
        });
      }).catch(function(failure) {
        returnToHostsAfterRecoveryFailure(failure);
      });
    };

    // Keep the Web UI hidden while the closing transition is shown. Reveal it only
    // shortly before the transition starts fading out, avoiding a flash of the page
    // background behind the animated starfield.
    var beginRecoveryAfterTransition = function() {
      logStreamTerminationRecovery('closing transition hidden; Apps UI shown');
      if (hasStreamError) {
        // The transition is now fully hidden and the Apps interface is visible.
        // Keep the error modal open until the user acknowledges it; refresh the
        // host's app list only after the dialog is dismissed.
        // Keep the Apps grid locked and dimmed while the error dialog is open.
        // The post-dialog showApps() refresh reuses the existing cards and unlocks
        // interaction only after the refreshed list has been rendered.
        if (typeof finishAppsModeAfterStreamTransition === 'function') {
          finishAppsModeAfterStreamTransition(true);
        }
        // Keep the other hosts polled while the error dialog is awaiting acknowledgement.
        // The selected host stays paused until its Apps recovery and box art downloads finish.
        if (typeof startPollingHosts === 'function') {
          startPollingHosts(api);
        }
        window._streamTerminationRecoveryInProgress = false;
        var errorQuitButton = document.getElementById('quitRunningAppBtn');
        if (errorQuitButton) errorQuitButton.disabled = false;
        logStreamTerminationRecovery('opening shared stream error dialog', {errorCode: errorCode, hasApiMessage: !!streamErrorApiMessage});
        warningDialog(t('Error'), streamErrorDialogMessage, function() {
          refreshHostAndReturnToApps();
        }, true, 'OK', {
          code: Number.isFinite(errorCode) && errorCode !== 0 ? errorCode : null,
          apiMessage: streamErrorApiMessage
        });
        return;
      }

      // The remote app shutdown request has already completed (or failed) while
      // the closing transition was visible. Refresh the host and Apps list now.
      window.setTimeout(refreshHostAndReturnToApps, 200);
    };

    var hideTransitionAndBeginRecovery = function() {
      logStreamTerminationRecovery('Apps UI fade completed; hiding closing transition');
      // showAppsMode has completed its UI fade and all app-list recovery work.
      // Restart ambient animation now, immediately before the transition fades out.
      if (typeof updateAmbientBackgroundActivation === 'function') {
        updateAmbientBackgroundActivation(true);
      }
      if (typeof hideStreamTransitionBackground === 'function') {
        hideStreamTransitionBackground(beginRecoveryAfterTransition);
      } else {
        var returnedToAppsLayer = document.getElementById('stream-transition-layer');
        if (returnedToAppsLayer) returnedToAppsLayer.style.display = 'none';
        beginRecoveryAfterTransition();
      }
    };

    var showAppsUiBeforeTransitionCloses = function() {
      // The previous engine remains authoritative throughout shutdown. Once all
      // closing operations have completed and Apps recovery begins, no engine
      // is active; clear both the session state and legacy diagnostics fields.
      resetStreamingEngineState(null);
      logStreamTerminationRecovery('restoring Apps UI');
      // showAppsMode completes the normal UI fade before invoking its callback.
      // Starting the transition fade there leaves only a brief overlap between layers.
      showAppsMode(true, hideTransitionAndBeginRecovery, true);
    };

    // Run every shutdown operation serially. Each step has a hard upper bound;
    // failures are logged and converted to a resolved step so later cleanup always runs.
    var runClosingStep = function(operationName, statusMessage, operation, timeoutMs, onFailure) {
      $('#loadingSpinnerMessage').text(statusMessage);
      logStreamTerminationRecovery('closing operation started', {operation: operationName});
      var pendingOperation = Promise.resolve().then(operation);
      return withOperationTimeout(pendingOperation, timeoutMs, operationName).then(function(result) {
        logStreamTerminationRecovery('closing operation completed', {operation: operationName});
        return result;
      }, function(error) {
        console.warn('%c[messages.js, handleMessage]', 'color: gray;', operationName + ' did not complete; continuing shutdown:', error);
        logStreamTerminationRecovery('closing operation failed or timed out; continuing', {
          operation: operationName,
          message: error && error.message ? error.message : String(error)
        });
        if (typeof onFailure === 'function') onFailure(error);
        return null;
      });
    };

    var runClosingSequence = function() {
      var sequence = Promise.resolve();

      // streamTerminated is the stream's terminal event. For ESPlusPlayer, wait
      // separately for the native WMP ServiceApplication process to disappear.
      if (window._activeStreamingEngine === 'ESPLUSPLAYER' && window.ESPlusPlayerTransport &&
          typeof window.ESPlusPlayerTransport.waitForTermination === 'function') {
        sequence = sequence.then(function() {
          return runClosingStep('WMP service shutdown', t('Stopping WMP service...'), function() {
            return window.ESPlusPlayerTransport.waitForTermination(5000);
          }, 5000);
        });
      }

      if (window.moonlightAmbilight && typeof window.moonlightAmbilight.shutdown === 'function') {
        sequence = sequence.then(function() {
          return Promise.resolve(window._ambilightStartPromise).catch(function() {}).then(function() {
            if (window._ambilightStartedForCurrentStream !== true) return null;
            return runClosingStep('Ambilight shutdown', t('Stopping Ambilight service...'), function() {
              return window.moonlightAmbilight.shutdown();
            }, 5000).then(function(result) {
              window._ambilightStartedForCurrentStream = false;
              return result;
            });
          });
        });
      }

      if (!window._directSmartHubLaunch) {
        sequence = sequence.then(function() {
          return runClosingStep('Local audio restoration', t('Restoring local audio engine...'), function() {
            return typeof setNavigationSoundEnabled === 'function'
              ? setNavigationSoundEnabled(navigationSoundPreferenceEnabled)
              : Promise.resolve();
          }, 10000);
        });
      }

      if (shouldQuitHostAppDuringTransition) {
        sequence = sequence.then(function() {
          $('#loadingSpinnerMessage').text(
            t('Requesting to close application %1$s...', activeStreamAppName));
          logStreamTerminationRecovery('sending host app shutdown request during closing transition', {
            appName: activeStreamAppName
          });

          // The stream is already terminating. Dispatch /cancel, but do not
          // hold the closing transition open for its HTTP response or the
          // refreshServerInfo() chained by api.quitApp(). Direct Smart Hub
          // launches use a separate lifecycle path with its own WMP ordering.
          try {
            Promise.resolve(api.quitApp()).catch(function(error) {
              console.warn('%c[messages.js, handleMessage]', 'color: gray;',
                'Host app shutdown request failed during stream termination:', error);
              logStreamTerminationRecovery('host app shutdown request failed asynchronously', {
                message: error && error.message ? error.message : String(error)
              });
            });
          } catch (error) {
            console.warn('%c[messages.js, handleMessage]', 'color: gray;',
              'Could not send host app shutdown request during stream termination:', error);
            logStreamTerminationRecovery('host app shutdown request could not be started', {
              message: error && error.message ? error.message : String(error)
            });
          }
        });
      }

      sequence.then(function() {
        $('#loadingSpinnerMessage').text(t('Loading Apps...'));
        logStreamTerminationRecovery('closing operations sequence completed');
        var remainingTransitionMs = streamTerminationMinimumVisibleMs -
          (Date.now() - streamTerminationTransitionShownAt);
        if (remainingTransitionMs > 0) {
          window.setTimeout(showAppsUiBeforeTransitionCloses, remainingTransitionMs);
        } else {
          showAppsUiBeforeTransitionCloses();
        }
      }).catch(function(unexpectedSequenceError) {
        // Defensive final guard: no unexpected cleanup exception may strand the UI.
        console.error('%c[messages.js, handleMessage]', 'color: red;', 'Unexpected closing sequence failure; continuing to Apps recovery:', unexpectedSequenceError);
        $('#loadingSpinnerMessage').text(t('Loading Apps...'));
        showAppsUiBeforeTransitionCloses();
      });
    };

  } else if (msg.indexOf('AmbilightProfile: ') === 0) {
    if (streamTerminationTransitionActive) return;
    var ambilightParts = msg.replace('AmbilightProfile: ', '').split('|');
    var ambilightHdr = ambilightParts[0] === '1';
    var ambilightColorSpace = parseInt(ambilightParts[1], 10);
    var ambilightFullRange = ambilightParts[2] === '1';
    if (ambilightColorSpace !== 0 && ambilightColorSpace !== 1 && ambilightColorSpace !== 2) {
      ambilightColorSpace = ambilightHdr ? 2 : 1;
    }
    window._ambilightColorProfile = {
      hdr: ambilightHdr,
      colorSpace: ambilightColorSpace,
      fullRange: ambilightFullRange
    };
    if (typeof window.startAmbilightForStreamIfEnabled === 'function') {
      window.startAmbilightForStreamIfEnabled();
    }
  } else if (msg.indexOf('NegotiatedAudio: ') === 0) {
    var negotiatedAudioMessage = msg.replace('NegotiatedAudio: ', '');
    window._negotiatedAudioInfo = negotiatedAudioMessage;
    var negotiatedAudio = negotiatedAudioMessage.split('|');
    if (typeof isBitrateOptimizationEnabled === 'function' && isBitrateOptimizationEnabled() &&
        typeof updateOptimizedBitrateAfterNegotiation === 'function') {
      updateOptimizedBitrateAfterNegotiation(negotiatedAudio[0], negotiatedAudio[1], negotiatedAudio[2]);
    }
  } else if (msg === 'Connection Established') {
    if (streamTerminationTransitionActive) return;
    if (performanceStatsSnapshotComplete && performanceStatsPendingFirstReveal) {
      handlePerformanceStatsSnapshotComplete('StatsSnapshotMsg: 1');
    }
    if (window._activeStreamingEngine === 'ESPLUSPLAYER' &&
        typeof isBitrateOptimizationEnabled === 'function' && isBitrateOptimizationEnabled() &&
        typeof updateOptimizedBitrateAfterNegotiation === 'function') {
      var nativeAudioPreferences = configSummarySnapshot && configSummarySnapshot.preferences;
      if (nativeAudioPreferences && nativeAudioPreferences.audioBackend === 'Disabled') {
        updateOptimizedBitrateAfterNegotiation('OFF', 0);
      }
    }
    confirmStreamingEngineConnection();
    // Ignore late native notifications after the startup sequence has already been aborted.
    if (window._streamStartupFailureHandled) return;

    // EMSS publishes its profile immediately before this event. WMP publishes
    // its profile only after the first accepted native video frame; wait for that
    // event rather than guessing from the requested HDR toggle.
    window._streamConnectionEstablished = true;
    if (typeof window.startAmbilightForStreamIfEnabled === 'function') {
      window.startAmbilightForStreamIfEnabled();
    }
    if (typeof clearStreamStartupWatchdog === 'function') clearStreamStartupWatchdog();
    console.info('[stream]', 'Stream connection established.');
    // Stop the connection watchdog; do not impose a separate first-frame deadline.
    // This marks connection setup, not the availability of the first decoded video frame.
    // Prepare the screen for video stream, but keep the negotiation animation visible
    // until the first decoded host frame arrives.
    $('body').css('backgroundColor', 'transparent');
    // ESPlusPlayer presents through its native Tizen surface, not #wasm_module.
    if (!window.isNativeStreamingEngineActive()) {
      $('#wasm_module').css('display', '');
      $('#wasm_module').focus();
    }
  } else if (msg.indexOf('MediaPipelineErrorMsg: ') === 0) {
    // MediaSource may report a format error while it is being closed. Such a
    // callback is a teardown side effect, not a failure of the active stream.
    if (window._manualStreamStopRequested || window._streamTerminationRecoveryInProgress) {
      console.log('%c[messages.js, handleMessage]', 'color: gray;', 'Ignoring media pipeline error during stream teardown.');
      return;
    }
    var mediaErrorPayload = msg.replace('MediaPipelineErrorMsg: ', '');
    // Keep the localized explanation as the primary message and preserve the
    // API payload verbatim for the smaller diagnostic line in the error dialog.
    pendingMediaPipelineErrorMessage = t('The TV media player reported an error.');
    pendingMediaPipelineApiMessage = mediaErrorPayload;
    stopStreamAfterMediaPipelineError();
    if (window._directSmartHubLaunch) {
      $('#loadingSpinnerMessage').text(pendingMediaPipelineErrorMessage);
    } else if (!window._streamStartupFailureHandled) {
      $('#loadingSpinnerMessage').text(t('The TV media player reported an error.'));
    }
  } else if (msg.indexOf('VideoTrackCloseErrorMsg: ') === 0) {
    // Ignore track-close errors emitted as a consequence of an intentional stop.
    if (window._manualStreamStopRequested || window._streamTerminationRecoveryInProgress) {
      console.log('%c[messages.js, handleMessage]', 'color: gray;', 'Ignoring video track close error during stream teardown.');
      return;
    }
    var videoTrackCloseApiMessage = msg.replace('VideoTrackCloseErrorMsg: ', '');
    pendingVideoTrackCloseErrorMessage = t(videoTrackCloseApiMessage);
    pendingVideoTrackCloseApiMessage = videoTrackCloseApiMessage;
    stopStreamAfterMediaPipelineError();
    if (window._directSmartHubLaunch) {
      $('#loadingSpinnerMessage').text(pendingVideoTrackCloseErrorMessage);
    }
  } else if (msg.indexOf('AudioTrackNotSupportedMsg: ') === 0) {
    if (window._streamStartupFailureHandled) return;
    var audioTrackDetails = msg.replace('AudioTrackNotSupportedMsg: ', '').split('|');
    audioTrackNotSupportedClosingMessage = t('An error occurred while creating the audio track for streaming.');
    if (audioTrackDetails.length === 5 &&
        audioTrackDetails.every(function(value) { return value.trim() !== ''; })) {
      audioTrackAddApiMessage = 'EMSS AddTrack(audio) returned kNotSupported (' + audioTrackDetails[4].trim() +
        '); track: ' + audioTrackDetails[0].trim() + '; EMSS decoding mode: ' +
        audioTrackDetails[1].trim() + '; stream codec: ' + audioTrackDetails[2].trim() +
        '; selected decoding mode: ' + audioTrackDetails[3].trim() + '.';
    } else {
      audioTrackAddApiMessage = 'EMSS AddTrack(audio) returned kNotSupported.';
    }
    $('#loadingSpinnerMessage').text(audioTrackNotSupportedClosingMessage);
  } else if (msg.indexOf('VideoTrackNotSupportedMsg: ') === 0) {
    if (window._streamStartupFailureHandled) return;
    var videoTrackDetails = msg.replace('VideoTrackNotSupportedMsg: ', '').split('|');
    videoTrackNotSupportedClosingMessage = t('An error occurred while creating the video track for streaming.');
    if (videoTrackDetails.length === 6 &&
        videoTrackDetails.every(function(value) { return value.trim() !== ''; })) {
      videoTrackAddApiMessage = 'EMSS AddTrack(video) returned kNotSupported (' + videoTrackDetails[5].trim() +
        '); codec: ' + videoTrackDetails[0].trim() + '; MIME/profile: ' + videoTrackDetails[1].trim() +
        '; resolution: ' + videoTrackDetails[2].trim() + 'x' + videoTrackDetails[3].trim() +
        '; frame rate: ' + videoTrackDetails[4].trim() + ' FPS; decoding mode: Hardware.';
    } else {
      videoTrackAddApiMessage = 'EMSS AddTrack(video) returned kNotSupported.';
    }
    $('#loadingSpinnerMessage').text(videoTrackNotSupportedClosingMessage);
  } else if (msg.indexOf('AudioTrackAddFailedMsg: ') === 0) {
    if (window._streamStartupFailureHandled) return;
    var audioTrackFailureDetails = msg.replace('AudioTrackAddFailedMsg: ', '').split('|');
    audioTrackNotSupportedClosingMessage = t('An error occurred while creating the audio track for streaming.');
    if (audioTrackFailureDetails.length === 5 &&
        audioTrackFailureDetails.every(function(value) { return value.trim() !== ''; })) {
      audioTrackAddApiMessage = 'EMSS AddTrack(audio) failed; track: ' + audioTrackFailureDetails[0].trim() +
        '; EMSS decoding mode: ' + audioTrackFailureDetails[1].trim() +
        '; stream codec: ' + audioTrackFailureDetails[2].trim() +
        '; selected decoding mode: ' + audioTrackFailureDetails[3].trim() +
        '; OperationResult: ' + audioTrackFailureDetails[4].trim() + '.';
    } else {
      audioTrackAddApiMessage = 'EMSS AddTrack(audio) failed.';
    }
    $('#loadingSpinnerMessage').text(audioTrackNotSupportedClosingMessage);
  } else if (msg.indexOf('VideoTrackAddFailedMsg: ') === 0) {
    if (window._streamStartupFailureHandled) return;
    var videoTrackFailureDetails = msg.replace('VideoTrackAddFailedMsg: ', '').split('|');
    videoTrackNotSupportedClosingMessage = t('An error occurred while creating the video track for streaming.');
    if (videoTrackFailureDetails.length === 6 &&
        videoTrackFailureDetails.every(function(value) { return value.trim() !== ''; })) {
      videoTrackAddApiMessage = 'EMSS AddTrack(video) failed; codec: ' + videoTrackFailureDetails[0].trim() +
        '; MIME/profile: ' + videoTrackFailureDetails[1].trim() +
        '; resolution: ' + videoTrackFailureDetails[2].trim() + 'x' + videoTrackFailureDetails[3].trim() +
        '; frame rate: ' + videoTrackFailureDetails[4].trim() + ' FPS; decoding mode: Hardware' +
        '; OperationResult: ' + videoTrackFailureDetails[5].trim() + '.';
    } else {
      videoTrackAddApiMessage = 'EMSS AddTrack(video) failed.';
    }
    $('#loadingSpinnerMessage').text(videoTrackNotSupportedClosingMessage);
  } else if (msg.indexOf('VideoTrackConfigInvalidMsg: ') === 0) {
    if (window._streamStartupFailureHandled) return;
    var invalidVideoConfig = msg.replace('VideoTrackConfigInvalidMsg: ', '').split('|');
    videoTrackNotSupportedClosingMessage = t('An error occurred while creating the video track for streaming.');
    if (invalidVideoConfig.length === 7 &&
        invalidVideoConfig.every(function(value) { return value.trim() !== ''; })) {
      videoTrackAddApiMessage = 'EMSS AddTrack(video) returned ' + invalidVideoConfig[0].trim() +
        ' (' + invalidVideoConfig[6].trim() + '); codec: ' + invalidVideoConfig[1].trim() +
        '; MIME/profile: ' + invalidVideoConfig[2].trim() + '; resolution: ' +
        invalidVideoConfig[3].trim() + 'x' + invalidVideoConfig[4].trim() +
        '; frame rate: ' + invalidVideoConfig[5].trim() + ' FPS; decoding mode: Hardware.';
    } else {
      videoTrackAddApiMessage = 'EMSS AddTrack(video) reported an invalid track configuration.';
    }
    $('#loadingSpinnerMessage').text(videoTrackNotSupportedClosingMessage);
  } else if (msg.indexOf('H264TrackRejectedMsg: ') === 0) {
    if (window._streamStartupFailureHandled) return;
    var h264TrackDetails = msg.replace('H264TrackRejectedMsg: ', '').split(',');
    if (h264TrackDetails.length === 4 && h264TrackDetails.every(function(value) { return value.trim() !== ''; })) {
      var h264Level = h264TrackDetails[0].trim();
      var h264Width = h264TrackDetails[1].trim();
      var h264Height = h264TrackDetails[2].trim();
      var h264FrameRate = h264TrackDetails[3].trim();
      h264TrackRejectionClosingMessage = t('The TV does not support the selected H.264 configuration (Level %1$s, %2$s×%3$s at %4$s FPS). Try a different manual H.264 level, reduce the resolution or frame rate, or select HEVC/AV1 if your host supports it.', h264Level, h264Width, h264Height, h264FrameRate);
      $('#loadingSpinnerMessage').text(t('The TV rejected H.264 Level %1$s (%2$s×%3$s at %4$s FPS).', h264Level, h264Width, h264Height, h264FrameRate));
    } else {
      h264TrackRejectionClosingMessage = t('The TV rejected the H.264 video configuration.');
      $('#loadingSpinnerMessage').text(h264TrackRejectionClosingMessage);
    }
  } else if (msg.indexOf('ProgressMsg: ') === 0) {
    if (window._streamStartupFailureHandled) return;
    // Show progress message below the transition bar, keeping the app title fixed above it.
    $('#loadingSpinnerMessage').text(translateBackendMessage(msg.replace('ProgressMsg: ', '')));
  } else if (msg.indexOf('TransientMsg: ') === 0) {
    if (window._streamStartupFailureHandled) return;
    var transientMessage = translateBackendMessage(msg.replace('TransientMsg: ', ''));
    if (window._directSmartHubLaunch ||
        (isInGame && window._normalStreamVideoReady !== true && !window._streamStartupFailureHandled)) {
      $('#loadingSpinnerMessage').text(transientMessage);
    } else {
      snackbarLogLong(transientMessage);
    }
  } else if (msg.indexOf('DialogMsg: ') === 0) {
    if (window._streamStartupFailureHandled) return;
    var apiDialogMessage = msg.replace('DialogMsg: ', '');
    var dialogMessage = translateBackendMessage(apiDialogMessage);
    if (window._directSmartHubLaunch) {
      // Smart Hub launch has no full UI: retain only a concise status, never API diagnostics.
      directSmartHubLaunchFailure(t('Unable to launch the selected app.'));
    } else {
      pendingStreamDialogMessage = dialogMessage;
      pendingStreamApiMessage = apiDialogMessage;
      $('#loadingSpinnerTitle').text(t('Connection Error'));
      $('#loadingSpinnerMessage').text(t('Unable to launch the selected app.'));
    }
  } else if (typeof msg === 'string' && msg.trim() === 'displayVideo') {
    // A late first-frame notification must not revive a stream whose startup failed.
    if (window._streamStartupFailureHandled) return;
    var nativeWmpVideo = window.getStreamingEngineState().active === 'ESPLUSPLAYER';
    // EMSS keeps its existing readiness boundary. WMP remains in startup until
    // the transition layer has actually disappeared over the native video.
    if (!nativeWmpVideo) {
      if (typeof clearStreamStartupWatchdog === 'function') clearStreamStartupWatchdog();
      markStreamingEngineVideoReady();
    }
    console.log('%c[messages.js, handleMessage]', 'color: gray;', 'Video-ready notification received.');
    // Prefer the browser's shared playback-ready handler. The video element's
    // "playing" event is also wired as a fallback for builds that omit this message.
    if (!window._directSmartHubLaunch) {
      if (typeof handleNormalStreamVideoReady === 'function') {
        handleNormalStreamVideoReady();
      } else {
        $('#listener').addClass('fullscreen');
        setTimeout(function() {
          if (typeof hideStreamTransitionBackground === 'function') hideStreamTransitionBackground();
        }, 100);
      }
    } else {
      if (typeof handleDirectSmartHubVideoReady === 'function') {
        handleDirectSmartHubVideoReady();
      } else {
        $('#listener').addClass('fullscreen');
      }
    }

  } else if (msg.indexOf('NoWarningMsg: ') === 0) {
    // Hide the connection warnings overlay
    fadeOutUiElement('connection-warnings', function() {
      $('#connection-warnings').css('background', 'transparent');
      $('#connection-warnings').text('');
    });
  } else if (msg.indexOf('WarningMsg: ') === 0) {
    // Show the connection warnings overlay
    $('#connection-warnings').css('background', 'rgba(0, 0, 0, 0.5)');
    $('#connection-warnings').text(translateBackendMessage(msg.replace('WarningMsg: ', '')));
    fadeInUiElement('connection-warnings', 'inline-block');
  } else if (msg.indexOf('StatsStateMsg: ') === 0) {
    var nextStatsEnabled = msg.replace('StatsStateMsg: ', '').trim() === '1';
    // The first state event communicates the saved startup preference. Later
    // events merely acknowledge JavaScript's explicit backend start/stop request.
    if (performanceStatsInitialPreference === null &&
        window._streamTransitionHiddenForSession !== true &&
        !performanceStatsCollectionRequested) {
      performanceStatsInitialPreference = nextStatsEnabled;
    }
  } else if (msg === 'Performance statistics worker could not be started') {
    // EMSS reports this explicit failure after rejecting the JS enable request.
    abortPerformanceStatsOverlayRequest();
  } else if (msg.indexOf('NoStatMsg: ') === 0) {
    // Backend stop acknowledgement only; JavaScript already hid the overlay.
  } else if (msg.indexOf('GameModeStatus: ') === 0) {
    if (performanceStatsGameModeStatusReady) return;
    window._confirmedGameMode = msg.replace('GameModeStatus: ', '').trim() === '1';
    performanceStatsGameModeStatusReady = true;
    setPerformanceStatsPill('game', window._confirmedGameMode);
    if (performanceStatsSnapshotComplete && performanceStatsPendingFirstReveal) {
      handlePerformanceStatsSnapshotComplete('StatsSnapshotMsg: 1');
    }
  } else if (msg.indexOf('EncryptionStatusMsg: ') === 0) {
    var encryptionStatusValue = Number(msg.replace('EncryptionStatusMsg: ', '').trim());
    if (Number.isInteger(encryptionStatusValue) && encryptionStatusValue >= 0) {
      currentStreamEncryptionStatus = encryptionStatusValue;
      if (typeof renderStreamEncryptionStatus === 'function') {
        renderStreamEncryptionStatus(currentStreamEncryptionStatus);
      }
    }
  } else if (msg.indexOf('StatsSessionInfoMsg: ') === 0) {
    // A one-time metadata event may already be queued when the overlay is hidden.
    // Cache it for the next reveal, but never mutate the frozen/visible layout.
    if (performanceStatsStreamTerminated || performanceStatsPresentationInitialized) return;
    var sessionInfoPayload = msg.replace('StatsSessionInfoMsg: ', '');
    var sessionInfoNewline = sessionInfoPayload.indexOf('\n');
    if (sessionInfoNewline >= 0) {
      var sessionInfoFlags = sessionInfoPayload.slice(0, sessionInfoNewline).trim().split('|');
      if (sessionInfoFlags[0] === '0' || sessionInfoFlags[0] === '1') {
        performanceStatsCaptureTimingSupported = sessionInfoFlags[0] === '1';
      }
      performanceStatsSessionInfoText = sessionInfoPayload.slice(sessionInfoNewline + 1);
    } else {
      performanceStatsCaptureTimingSupported = false;
      performanceStatsSessionInfoText = sessionInfoPayload;
    }
    if (performanceStatsSnapshotComplete && performanceStatsPendingFirstReveal) {
      handlePerformanceStatsSnapshotComplete('StatsSnapshotMsg: 1');
    }
  } else if (msg.indexOf('StatMsg: ') === 0) {
    if (performanceStatsStreamTerminated || !performanceStatsCollectionRequested) return;
    var sourceStatsText = msg.replace('StatMsg: ', '');
    if (!sourceStatsText) return;
    if (typeof window.avProbeUpdate === 'function') window.avProbeUpdate(sourceStatsText);
    if (performanceStatsPendingFirstReveal) {
      if (!performanceStatsPendingSnapshot) performanceStatsPendingSnapshot = {};
      performanceStatsPendingSnapshot.statsText = sourceStatsText;
      if (performanceStatsSnapshotComplete) {
        handlePerformanceStatsSnapshotComplete('StatsSnapshotMsg: 1');
      }
    } else if (performanceStatsOverlayVisible) {
      var statsElements = ensurePerformanceStatsOverlayElements();
      if (statsElements) {
        var combinedStatsText = [performanceStatsSessionInfoText || '', sourceStatsText]
          .filter(function(part) { return part !== ''; }).join('\n');
        renderPerformanceStatsText(statsElements.text,
          translateBackendMessage(combinedStatsText), combinedStatsText);
      }
    }
  } else if (msg.indexOf('HostLatencyMsg: ') === 0) {
    if (!performanceStatsStreamTerminated && performanceStatsCollectionRequested) {
      handlePerformanceStatsHostLatencyMessage(msg);
    }
  } else if (msg.indexOf('GraphMsg: ') === 0) {
    if (!performanceStatsStreamTerminated && performanceStatsCollectionRequested) {
      handlePerformanceStatsGraphMessage(msg);
    }
  } else if (msg.indexOf('StatsSnapshotMsg: ') === 0) {
    if (!performanceStatsStreamTerminated && performanceStatsCollectionRequested) {
      handlePerformanceStatsSnapshotComplete(msg);
    }
  } else if (msg.indexOf('controllerRumble: ') === 0) {
    const eventData = msg.split(' ')[1].split(',');
    const gamepadIdx = parseInt(eventData[0]);
    const weakMagnitude = parseFloat(eventData[1]);
    const strongMagnitude = parseFloat(eventData[2]);
    const gamepads = navigator.getGamepads();
    const gamepad = gamepads[gamepadIdx];
    // Check if the gamepad exists and if it has a vibrationActuator associated with it
    if (gamepad && gamepad.vibrationActuator) {
      console.log('%c[messages.js, handleMessage]', 'color: gray;', 'Playing rumble on gamepad ' + gamepadIdx + ' with weak magnitude ' + weakMagnitude + ' and strong magnitude ' + strongMagnitude + '...');
      gamepad.vibrationActuator.playEffect('dual-rumble', {
        startDelay: 0,
        duration: 5000, // Moonlight should be sending another rumble event when stopping
        weakMagnitude: weakMagnitude,
        strongMagnitude: strongMagnitude,
      });
    } else {
      console.warn('%c[messages.js, handleMessage]', 'color: gray;', 'Warning: Gamepad ' + gamepadIdx + ' does not support the rumble feature!');
    }
  } else if (msg === 'toggleStatsRequest') {
    // Native keyboard shortcut is routed back through the same JavaScript owner.
    togglePerformanceStatsOverlay();
  } else if (msg.indexOf('openStreamMenu') === 0) {
    // The native gamepad handler requests the existing UI menu; JS only presents it.
    if (typeof openStreamMenuFromGamepad === 'function') openStreamMenuFromGamepad();
  } else if (msg.indexOf('mouseEmulationOn') === 0) {
    // Show mouse emulation enable status as a notification
    snackbarLogLong('Mouse emulation is activated');
  } else if (msg.indexOf('mouseEmulationOff') === 0) {
    // Show mouse emulation disable status as notification
    snackbarLogLong('Mouse emulation is deactivated');
  }
}