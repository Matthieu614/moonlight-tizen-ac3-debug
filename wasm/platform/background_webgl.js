(function(global) {
  'use strict';

  var canvas = document.getElementById('background-layer');
  if (!canvas) return;

  // Keep the render target tiny. The browser compositor scales these four
  // GPU-resident pixels to the full UI viewport.
  canvas.width = 2;
  canvas.height = 2;

  var options = {
    preserveDrawingBuffer: true,
    antialias: false,
    alpha: false,
    depth: false,
    stencil: false
  };
  var gl = canvas.getContext('webgl', options) ||
    canvas.getContext('experimental-webgl', options);

  // A solid theme color is preferable to falling back to a full-screen CSS
  // gradient or a software canvas if WebGL is unavailable.
  if (!gl) {
    canvas.style.display = 'none';
    console.warn('[background_webgl.js] WebGL is unavailable; using the flat theme background.');
    return;
  }

  gl.enable(gl.SCISSOR_TEST);

  function parseColor(value) {
    var color = String(value || '').trim();
    var match = color.match(/^#([0-9a-f]{3}|[0-9a-f]{6})$/i);
    if (match) {
      var hex = match[1];
      if (hex.length === 3) {
        hex = hex.charAt(0) + hex.charAt(0) +
          hex.charAt(1) + hex.charAt(1) +
          hex.charAt(2) + hex.charAt(2);
      }
      return [
        parseInt(hex.slice(0, 2), 16),
        parseInt(hex.slice(2, 4), 16),
        parseInt(hex.slice(4, 6), 16)
      ];
    }

    match = color.match(/^rgba?\(\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)/i);
    if (match) {
      return [
        Math.max(0, Math.min(255, Number(match[1]))),
        Math.max(0, Math.min(255, Number(match[2]))),
        Math.max(0, Math.min(255, Number(match[3])))
      ];
    }
    return [0, 0, 0];
  }

  function renderTheme() {
    var style = global.getComputedStyle(document.body);
    var top = parseColor(style.getPropertyValue('--theme-background'));
    var bottom = parseColor(style.getPropertyValue('--theme-background-dark'));
    var pixels = [top, top, bottom, bottom];

    // WebGL's origin is bottom-left. The top two texels carry the upper
    // theme color; the bottom two carry the darker endpoint.
    for (var i = 0; i < pixels.length; i++) {
      var pixel = pixels[i];
      gl.scissor(i % 2, i < 2 ? 1 : 0, 1, 1);
      gl.clearColor(pixel[0] / 255, pixel[1] / 255, pixel[2] / 255, 1);
      gl.clear(gl.COLOR_BUFFER_BIT);
    }
  }

  renderTheme();

  // Theme selection updates data-color-theme on body. Repaint only the 2x2
  // backing surface when that attribute changes; never on navigation/focus.
  var observer = new MutationObserver(function(records) {
    for (var i = 0; i < records.length; i++) {
      if (records[i].attributeName === 'data-color-theme') {
        renderTheme();
        break;
      }
    }
  });
  observer.observe(document.body, {
    attributes: true,
    attributeFilter: ['data-color-theme']
  });

  global.ThemeBackgroundWebGL = {
    update: renderTheme
  };
})(window);
