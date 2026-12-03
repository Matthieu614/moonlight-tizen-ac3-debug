(function(global) {
  'use strict';

  var fallback = document.getElementById('background-layer');
  var canvas = document.getElementById('background-webgl-canvas');
  if (!fallback || !canvas) return;

  // The application performs its WebGL 2.0 capability check during startup.
  // Reuse that browser-global capability signal; do not probe WebGL 1.0.
  if (!global.WebGL2RenderingContext) return;

  canvas.width = 2;
  canvas.height = 2;

  var gl = null;
  try {
    gl = canvas.getContext('webgl2', {
      alpha: false,
      antialias: false,
      depth: false,
      stencil: false,
      preserveDrawingBuffer: true
    });
  } catch (error) {
    console.warn('[background_webgl.js] WebGL 2.0 context creation failed; retaining CSS fallback.', error);
    return;
  }

  // A constructor check alone is not sufficient if context creation fails.
  // In that case the original gradient and SVG grain stay visible.
  if (!gl) {
    console.warn('[background_webgl.js] WebGL 2.0 context unavailable; retaining CSS fallback.');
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

    for (var i = 0; i < pixels.length; i++) {
      var pixel = pixels[i];
      gl.scissor(i % 2, i < 2 ? 1 : 0, 1, 1);
      gl.clearColor(pixel[0] / 255, pixel[1] / 255, pixel[2] / 255, 1);
      gl.clear(gl.COLOR_BUFFER_BIT);
    }
  }

  renderTheme();

  // Reveal the WebGL surface only after successful context creation and draw.
  canvas.style.display = 'block';
  fallback.classList.add('background-webgl-active');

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

  canvas.addEventListener('webglcontextlost', function(event) {
    event.preventDefault();
    canvas.style.display = 'none';
    fallback.classList.remove('background-webgl-active');
  }, false);

  global.ThemeBackgroundWebGL = {
    update: renderTheme
  };
})(window);
