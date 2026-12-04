(function(global) {
  'use strict';

  var backgroundLayer = document.getElementById('background-layer');
  if (!backgroundLayer) return;

  function activateCssFallback() {
    // Enforce mutual exclusion: never leave WebGL surfaces behind the CSS fallback.
    var upper = document.getElementById('background-webgl-canvas');
    var lower = document.getElementById('background-webgl-gradient-canvas');
    if (upper && upper.parentNode) upper.parentNode.removeChild(upper);
    if (lower && lower.parentNode) lower.parentNode.removeChild(lower);
    backgroundLayer.classList.add('background-css-fallback-active');
  }

  // No CSS gradient by default. Enable it only when WebGL 2.0 is unavailable.
  if (global._ambientWebGL2Supported !== true) {
    activateCssFallback();
    return;
  }

  var upperCanvas = document.createElement('canvas');
  upperCanvas.id = 'background-webgl-canvas';
  upperCanvas.setAttribute('aria-hidden', 'true');

  // The upper surface is a single solid-color pixel, stretched by the compositor.
  upperCanvas.width = 1;
  upperCanvas.height = 1;

  // The lower surface uses two rows so the compositor interpolates the gradient.
  var TEXTURE_SIZE = 2;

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
    activateCssFallback();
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

    // Upper 40%: one uniform color. Lower 60%: transition from that color to dark.
    upperGl.clearColor(top[0] / 255, top[1] / 255, top[2] / 255, 1);
    upperGl.clear(upperGl.COLOR_BUFFER_BIT);
    paintRows(lowerGl, top, bottom);
  }

  try {
    renderTheme();
  } catch (error) {
    console.error('[background_webgl.js] Background WebGL painting failed after startup initialization.', error);
    releaseContext(upperGl);
    releaseContext(lowerGl);
    activateCssFallback();
    return;
  }

  // WebGL and CSS fallback are mutually exclusive. Remove the fallback state
  // before inserting either GPU surface.
  backgroundLayer.classList.remove('background-css-fallback-active');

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
    activateCssFallback();
  }

  upperCanvas.addEventListener('webglcontextlost', restoreFallback, false);
  lowerCanvas.addEventListener('webglcontextlost', restoreFallback, false);

  global.ThemeBackgroundWebGL = {
    update: renderTheme
  };
})(window);
