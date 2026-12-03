(function(global) {
  'use strict';
  var IDLE_TIMEOUT_MS = 60000;
  var LOGO_MOVE_INTERVAL_MS = 4000;
  var screensaverEnabled = true;
  var screensaverInitialized = false;
  var screensaverVisible = false;
  var idleTimeout = null;
  var logoMoveInterval = null;
  var logoMoveTimeout = null;
  var layerObserver = null;
  var activityListenersAttached = false;
  var activityEvents = ['keydown','keyup','keypress','mousedown','mouseup','mousemove','click','wheel',
    'pointerdown','pointerup','pointermove','touchstart','touchmove','touchend','touchcancel',
    'gamepadinputchanged'];

  function elements() {
    return { overlay: document.getElementById('screensaver-overlay'),
      content: document.getElementById('screensaver-content') };
  }
  function clearIdleTimeout() {
    if (idleTimeout !== null) { window.clearTimeout(idleTimeout); idleTimeout = null; }
  }
  function eligible() {
    if (!screensaverInitialized || !screensaverEnabled || document.hidden || global._directSmartHubLaunch ||
        global.isInGame === true || typeof global.isMainUiLayerActive !== 'function' ||
        !global.isMainUiLayerActive()) return false;
    var transition = document.getElementById('stream-transition-layer');
    return !!transition && window.getComputedStyle(transition).display === 'none';
  }
  function chooseLogoPosition() {
    var content = elements().content;
    if (!content || !screensaverVisible) return;
    var bounds = content.getBoundingClientRect();
    var width = window.innerWidth || document.documentElement.clientWidth;
    var height = window.innerHeight || document.documentElement.clientHeight;
    var margin = Math.max(24, Math.round(Math.min(width, height) * 0.06));
    var minX = margin + bounds.width / 2, maxX = width - margin - bounds.width / 2;
    var minY = margin + bounds.height / 2, maxY = height - margin - bounds.height / 2;
    if (maxX < minX) minX = maxX = width / 2;
    if (maxY < minY) minY = maxY = height / 2;
    content.style.left = (minX + Math.random() * (maxX - minX)) + 'px';
    content.style.top = (minY + Math.random() * (maxY - minY)) + 'px';
  }
  function setAmbientRenderersPaused(paused) {
    var renderers = [global.AmbientWavesWebGL, global.AmbientBubblesWebGL,
      global.AmbientSymbolsWebGL, global.AmbientPipelinesWebGL,
      global.AmbientGroundVanta, global.AmbientCellsVanta];
    var method = paused ? 'pause' : 'resume';
    renderers.forEach(function(renderer) {
      if (renderer && typeof renderer[method] === 'function') renderer[method]();
    });
  }

  function hide() {
    var wasVisible = screensaverVisible;
    var e = elements();
    if (logoMoveInterval !== null) { window.clearInterval(logoMoveInterval); logoMoveInterval = null; }
    if (logoMoveTimeout !== null) { window.clearTimeout(logoMoveTimeout); logoMoveTimeout = null; }
    if (e.content) e.content.classList.remove('is-visible');
    if (e.overlay && screensaverVisible) {
      e.overlay.classList.remove('is-visible');
      e.overlay.setAttribute('aria-hidden', 'true');
    }
    screensaverVisible = false;
    if (wasVisible && !document.hidden) setAmbientRenderersPaused(false);
  }

  function relocateLogo() {
    var content = elements().content;
    if (!content || !screensaverVisible) return;
    content.classList.remove('is-visible');
    logoMoveTimeout = window.setTimeout(function() {
      logoMoveTimeout = null;
      if (!screensaverVisible) return;
      chooseLogoPosition();
      content.classList.add('is-visible');
    }, 220);
  }
  function show() {
    var e = elements();
    if (!e.overlay || !e.content || !eligible()) return;
    setAmbientRenderersPaused(true);
    screensaverVisible = true;
    e.overlay.classList.add('is-visible');
    e.overlay.setAttribute('aria-hidden', 'false');
    chooseLogoPosition();
    e.content.classList.add('is-visible');
    logoMoveInterval = window.setInterval(relocateLogo, LOGO_MOVE_INTERVAL_MS);
  }
  function syncActivityListeners() {
    // Activity monitoring is needed only while the normal UI is idle and eligible
    // for the screensaver. Do not retain input listeners during transitions or streams.
    var shouldAttach = eligible();
    if (shouldAttach === activityListenersAttached) return;
    activityEvents.forEach(function(name) {
      if (shouldAttach) window.addEventListener(name, handleActivity, true);
      else window.removeEventListener(name, handleActivity, true);
    });
    activityListenersAttached = shouldAttach;
  }

  function syncScreensaverTimer() {
    syncActivityListeners();
    if (!eligible()) {
      clearIdleTimeout(); hide(); return;
    }
    if (!screensaverVisible) setAmbientRenderersPaused(false);
    if (screensaverVisible || idleTimeout !== null) return;
    idleTimeout = window.setTimeout(function() {
      idleTimeout = null;
      if (eligible()) show(); else syncScreensaverTimer();
    }, IDLE_TIMEOUT_MS);
  }
  function handleActivity() {
    if (!screensaverInitialized) return;
    hide(); clearIdleTimeout(); syncScreensaverTimer();
  }
  function setScreensaverEnabled(enabled) {
    screensaverEnabled = enabled === true;
    // Apply the eligibility change immediately so disabling the screensaver
    // also detaches all activity listeners without waiting for a layer mutation.
    syncActivityListeners();
    if (!screensaverEnabled) { clearIdleTimeout(); hide(); return; }
    syncScreensaverTimer();
  }
  function initializeScreensaver() {
    if (screensaverInitialized || global._directSmartHubLaunch) return;
    var e = elements();
    var mainUi = document.getElementById('main-ui-layer');
    var transition = document.getElementById('stream-transition-layer');
    if (!e.overlay || !e.content || !mainUi || !transition) return;
    screensaverInitialized = true;
    document.addEventListener('visibilitychange', syncScreensaverTimer);
    if (typeof MutationObserver === 'function') {
      layerObserver = new MutationObserver(syncScreensaverTimer);
      layerObserver.observe(mainUi, { attributes:true, attributeFilter:['class','style'] });
      layerObserver.observe(transition, { attributes:true, attributeFilter:['class','style'] });
    }
    syncScreensaverTimer();
  }
  global.initializeScreensaver = initializeScreensaver;
  global.setScreensaverEnabled = setScreensaverEnabled;
  global.syncScreensaverTimer = syncScreensaverTimer;
})(window);
