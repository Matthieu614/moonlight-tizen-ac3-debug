(function(global) {
  'use strict';

  var fallback = document.getElementById('background-layer');
  var canvas = document.getElementById('background-webgl-canvas');
  if (!fallback || !canvas) return;

  // The application performs its WebGL 2.0 capability check during startup.
  // Reuse that browser-global capability signal; do not probe WebGL 1.0.
  if (!global.WebGL2RenderingContext) return;

  // Keep the backing texture tiny, but tall enough to reproduce the CSS
  // gradient profile rather than approximating it with two flat color bands.
  var TEXTURE_WIDTH = 2;
  var TEXTURE_HEIGHT = 256;
  canvas.width = TEXTURE_WIDTH;
  canvas.height = TEXTURE_HEIGHT;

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

    // Match the original CSS:
    //   linear-gradient(to bottom, top 0%, top 40%, bottom 100%)
    // WebGL's framebuffer origin is bottom-left, so invert the row position.
    // Sampling the same piecewise-linear color ramp into a 2x256 texture keeps
    // the render target small while preserving the original visual profile.
    for (var row = 0; row < TEXTURE_HEIGHT; row++) {
      var screenPosition = 1 - ((row + 0.5) / TEXTURE_HEIGHT);
      var amount = screenPosition <= 0.4
        ? 0
        : (screenPosition - 0.4) / 0.6;
      var inverse = 1 - amount;
      var red = (top[0] * inverse + bottom[0] * amount) / 255;
      var green = (top[1] * inverse + bottom[1] * amount) / 255;
      var blue = (top[2] * inverse + bottom[2] * amount) / 255;

      gl.scissor(0, row, TEXTURE_WIDTH, 1);
      gl.clearColor(red, green, blue, 1);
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
