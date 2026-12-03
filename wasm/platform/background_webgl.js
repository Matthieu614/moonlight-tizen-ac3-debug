(function(global) {
  'use strict';

  var backgroundLayer = document.getElementById('background-layer');
  if (!backgroundLayer) return;

  function activateCssFallback() {
    backgroundLayer.classList.add('background-css-fallback-active');
  }

  // Rendering mode was fixed by the initial document-head capability probe.
  // Never switch to fallback during this application run.
  if (global._ambientWebGL2Supported !== true) {
    activateCssFallback();
    return;
  }

  var upperCanvas = document.createElement('canvas');
  upperCanvas.id = 'background-webgl-canvas';
  upperCanvas.width = 2;
  upperCanvas.height = 2;
  upperCanvas.setAttribute('aria-hidden', 'true');

  // Both surfaces use the SamSUCKS technique: a 2x2 WebGL canvas is
  // stretched by the compositor. Two stacked surfaces preserve Moonlight's
  // 40% solid-color stop followed by the 60% linear transition.
  var TEXTURE_SIZE = 2;
  upperCanvas.width = TEXTURE_SIZE;
  upperCanvas.height = TEXTURE_SIZE;

  var lowerCanvas = document.createElement('canvas');
  lowerCanvas.id = 'background-webgl-gradient-canvas';
  lowerCanvas.width = TEXTURE_SIZE;
  lowerCanvas.height = TEXTURE_SIZE;
  lowerCanvas.setAttribute('aria-hidden', 'true');

  function createContext(canvas) {
    try {
      return canvas.getContext('webgl2', {
        alpha: false,
        antialias: false,
        depth: false,
        stencil: false,
        preserveDrawingBuffer: true
      });
    } catch (error) {
      console.error('[background_webgl.js] Initial WebGL 2.0 capability probe succeeded, but a background context could not be created.', error);
      return null;
    }
  }

  var upperGl = createContext(upperCanvas);
  var lowerGl = createContext(lowerCanvas);

  function releaseContext(context) {
    if (!context) return;
    var extension = context.getExtension('WEBGL_lose_context');
    if (extension) extension.loseContext();
  }

  if (!upperGl || !lowerGl) {
    console.error('[background_webgl.js] Background WebGL context initialization failed after the startup capability probe.');
    releaseContext(upperGl);
    releaseContext(lowerGl);
    return;
  }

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

  function paintRows(gl, top, bottom) {
    gl.enable(gl.SCISSOR_TEST);

    // WebGL's framebuffer origin is bottom-left. Paint two horizontal
    // texel rows; the compositor performs the full-screen bilinear scaling.
    gl.scissor(0, 1, TEXTURE_SIZE, 1);
    gl.clearColor(top[0] / 255, top[1] / 255, top[2] / 255, 1);
    gl.clear(gl.COLOR_BUFFER_BIT);

    gl.scissor(0, 0, TEXTURE_SIZE, 1);
    gl.clearColor(bottom[0] / 255, bottom[1] / 255, bottom[2] / 255, 1);
    gl.clear(gl.COLOR_BUFFER_BIT);

    gl.disable(gl.SCISSOR_TEST);
  }

  function renderTheme() {
    var style = global.getComputedStyle(document.body);
    var top = parseColor(style.getPropertyValue('--theme-background'));
    var bottom = parseColor(style.getPropertyValue('--theme-background-dark'));

    // Upper 40%: a solid 2x2 surface. Lower 60%: a 2x2 surface
    // interpolating from the original base color to the original dark color.
    paintRows(upperGl, top, top);
    paintRows(lowerGl, top, bottom);
  }

  try {
    renderTheme();
  } catch (error) {
    console.error('[background_webgl.js] Background WebGL painting failed after startup initialization.', error);
    releaseContext(upperGl);
    releaseContext(lowerGl);
    return;
  }

  // Insert the GPU surfaces only after both contexts have been initialized
  // and painted successfully.
  backgroundLayer.appendChild(upperCanvas);
  backgroundLayer.appendChild(lowerCanvas);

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

  function restoreFallback(event) {
    observer.disconnect();

    // If only one of the two contexts was lost, explicitly release the other.
    var survivingGl = event.currentTarget === upperCanvas ? lowerGl : upperGl;
    releaseContext(survivingGl);

    if (upperCanvas.parentNode) upperCanvas.parentNode.removeChild(upperCanvas);
    if (lowerCanvas.parentNode) lowerCanvas.parentNode.removeChild(lowerCanvas);
    global.ThemeBackgroundWebGL = null;
  }

  upperCanvas.addEventListener('webglcontextlost', restoreFallback, false);
  lowerCanvas.addEventListener('webglcontextlost', restoreFallback, false);

  global.ThemeBackgroundWebGL = {
    update: renderTheme
  };
})(window);
