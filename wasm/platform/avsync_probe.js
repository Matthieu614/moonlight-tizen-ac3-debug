// AV sync probe (diagnostic build only, not intended for upstream).
// Shows a QR code with the stream configuration and the native "AV probe" values
// so that a filmed test can be analysed automatically.
(function() {
  var canvas = null;
  var hideTimer = null;
  var firstUpdateMs = 0;

  function activePills() {
    var state = window._performanceStatsPillState || {};
    return Object.keys(state).filter(function(key) { return state[key] === true; }).join(',');
  }

  function settingsPart() {
    var s = window._avProbeSettings || {};
    var keys = ['audioBackend', 'audioSync', 'framePacing', 'dolbyDecodingMode', 'gameMode',
      'audioConfig', 'frameRate', 'bitrate', 'videoCodec', 'hdrMode', 'audioPlaybackMode'];
    return keys.map(function(key) {
      var value = s[key];
      if (value === true) value = 1;
      if (value === false) value = 0;
      if (value === undefined || value === null) value = '';
      return key + '=' + String(value).replace(/[|;]/g, '');
    }).join(';');
  }

  function ensureCanvas() {
    if (canvas && canvas.parentNode) return canvas;
    canvas = document.createElement('canvas');
    canvas.id = 'avprobe-qr';
    canvas.style.position = 'fixed';
    canvas.style.top = '3vh';
    canvas.style.right = '3vw';
    canvas.style.zIndex = '2147483647';
    canvas.style.imageRendering = 'pixelated';
    document.body.appendChild(canvas);
    return canvas;
  }

  function draw(payload) {
    if (typeof qrcode !== 'function') return;
    var qr = qrcode(0, 'M');
    qr.addData(payload);
    qr.make();
    var modules = qr.getModuleCount();
    var quiet = 4;
    var cell = 6;
    var size = (modules + quiet * 2) * cell;
    var c = ensureCanvas();
    if (c.width !== size) { c.width = size; c.height = size; }
    var ctx = c.getContext('2d');
    ctx.fillStyle = '#ffffff';
    ctx.fillRect(0, 0, size, size);
    ctx.fillStyle = '#000000';
    for (var r = 0; r < modules; r++) {
      for (var col = 0; col < modules; col++) {
        if (qr.isDark(r, col)) ctx.fillRect((col + quiet) * cell, (r + quiet) * cell, cell, cell);
      }
    }
    c.style.display = '';
  }

  window.avProbeUpdate = function(statsText) {
    var match = String(statsText || '').match(
      /AV probe: ([+-]?\d+(?:\.\d+)?) ms \(start ([+-]?\d+(?:\.\d+)?) ms, n=(\d+)\/(\d+)\)/);
    var queue = String(statsText || '').match(
      /AV queue: (\d+) ms \(max (\d+) ms, drops (\d+), audio inits (\d+)\)/);
    var arrival = String(statsText || '').match(
      /AV arrival: ([+-]?\d+(?:\.\d+)?) ms \[([+-]?\d+) ; ([+-]?\d+)\] \(pairs (\d+), flashes (\d+), beeps (\d+)\)/);
    var arrivalWait = String(statsText || '').match(/AV arrival: waiting \(flashes (\d+), beeps (\d+)\)/);
    var now = Date.now();
    if (!firstUpdateMs) firstUpdateMs = now;
    var payload = 'MLAV1|t=' + ((now - firstUpdateMs) / 1000).toFixed(1) +
      '|sk=' + (match ? match[1] : '') +
      '|s0=' + (match ? match[2] : '') +
      '|na=' + (match ? match[3] : '') +
      '|nv=' + (match ? match[4] : '') +
      '|q=' + (queue ? queue[1] : '') +
      '|qmax=' + (queue ? queue[2] : '') +
      '|dr=' + (queue ? queue[3] : '') +
      '|ai=' + (queue ? queue[4] : '') +
      '|arr=' + (arrival ? arrival[1] : '') +
      '|arrmin=' + (arrival ? arrival[2] : '') +
      '|arrmax=' + (arrival ? arrival[3] : '') +
      '|np=' + (arrival ? arrival[4] : '0') +
      '|nf=' + (arrival ? arrival[5] : (arrivalWait ? arrivalWait[1] : '')) +
      '|nb=' + (arrival ? arrival[6] : (arrivalWait ? arrivalWait[2] : '')) +
      '|gm=' + (window._confirmedGameMode === true ? 1 : (window._confirmedGameMode === false ? 0 : '')) +
      '|eng=' + (window._activeStreamingEngine || '') +
      '|pills=' + activePills() +
      '|' + settingsPart();
    try { draw(payload); } catch (error) { console.warn('[avprobe] QR draw failed', error); }
    if (hideTimer) clearTimeout(hideTimer);
    hideTimer = setTimeout(function() {
      if (canvas) canvas.style.display = 'none';
      firstUpdateMs = 0;
    }, 3000);
  };
})();
