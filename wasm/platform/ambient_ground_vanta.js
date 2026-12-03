/* Vanta.js Waves wrapper for the Ground ambient background. */
(function(global) {
  'use strict';

  function createInstance() {

  var effect = null;
  var activeContainer = null;
  var paused = false;
  var ACCENT_BRIGHTNESS_FACTOR = 0.3;
  var ACCENT_SATURATION_FACTOR = 0.65;
  var AMBIENT_LIGHT_INTENSITY = 0.75;

  function readAccentColor() {
    var value = global.getComputedStyle(document.body)
      .getPropertyValue('--theme-accent').trim();
    var match = /^#([0-9a-f]{3}|[0-9a-f]{6})$/i.exec(value);
    if (match) {
      var hex = match[1];
      if (hex.length === 3) hex = hex.replace(/(.)/g, '$1$1');
      return parseInt(hex, 16);
    }
    match = /^rgba?\(\s*(\d+)[, ]+\s*(\d+)[, ]+\s*(\d+)/i.exec(value);
    if (match) {
      return (Number(match[1]) << 16) | (Number(match[2]) << 8) | Number(match[3]);
    }
    return 0x00a3c6;
  }

  function readGroundColor() {
    var accent = readAccentColor();
    var red = (accent >> 16) & 0xff;
    var green = (accent >> 8) & 0xff;
    var blue = accent & 0xff;
    var luminance = red * 0.2126 + green * 0.7152 + blue * 0.0722;
    red = Math.round((luminance + (red - luminance) * ACCENT_SATURATION_FACTOR) * ACCENT_BRIGHTNESS_FACTOR);
    green = Math.round((luminance + (green - luminance) * ACCENT_SATURATION_FACTOR) * ACCENT_BRIGHTNESS_FACTOR);
    blue = Math.round((luminance + (blue - luminance) * ACCENT_SATURATION_FACTOR) * ACCENT_BRIGHTNESS_FACTOR);
    return (red << 16) | (green << 8) | blue;
  }

  function pause() {
    if (paused) return;
    paused = true;
    if (!effect) return;
    if (effect.req !== undefined && effect.req !== null) {
      global.cancelAnimationFrame(effect.req);
      effect.req = 0;
    }
  }

  function resume() {
    if (!paused) return;
    paused = false;
    if (!effect || typeof effect.animationLoop !== 'function') return;
    effect.prevNow = global.performance && global.performance.now ? global.performance.now() : Date.now();
    if (!effect.req) effect.req = global.requestAnimationFrame(effect.animationLoop);
  }

  function stop() {
    paused = false;
    var previousEffect = effect;
    var previousContainer = activeContainer;
    var previousRenderer = previousEffect && previousEffect.renderer;
    effect = null;
    activeContainer = null;

    if (previousEffect && typeof previousEffect.destroy === 'function') {
      try {
        previousEffect.destroy();
      } catch (error) {
        console.warn('[Ground] Could not destroy Vanta effect:', error);
      }
    }

    // Vanta 0.5.24 cancels its animation loop and disposes scene objects, but
    // does not dispose the WebGLRenderer itself. Release it explicitly and
    // lose its context so switching views does not retain GPU resources.
    if (previousRenderer) {
      try {
        previousRenderer.dispose();
      } catch (error) {
        console.warn('[Ground] Could not dispose the WebGL renderer:', error);
      }
      try {
        if (typeof previousRenderer.forceContextLoss === 'function') {
          previousRenderer.forceContextLoss();
        }
      } catch (error) {
        console.warn('[Ground] Could not release the WebGL context:', error);
      }
    }

    // Vanta normally removes its renderer canvas during destroy. Clear the
    // dedicated container as a defensive guarantee against orphaned nodes.
    if (previousContainer) {
      while (previousContainer.firstChild) {
        previousContainer.removeChild(previousContainer.firstChild);
      }
    }
  }

  function tuneTriangleContrast() {
    var lights = effect && effect.scene && effect.scene.children || [];
    for (var i = 0; i < lights.length; i++) {
      if (lights[i] && lights[i].isAmbientLight) {
        lights[i].intensity = AMBIENT_LIGHT_INTENSITY;
      }
    }
  }

  function updateThemeColor() {
    if (effect && typeof effect.setOptions === 'function') {
      effect.setOptions({ color: readGroundColor() });
    }
  }

  function start(container) {
    if (!container || !global.THREE || !global.VANTA ||
        typeof global.VANTA.WAVES !== 'function') return false;

    if (effect && activeContainer === container) {
      updateThemeColor();
      return true;
    }

    stop();
    try {
      effect = global.VANTA.WAVES({
        el: container,
        THREE: global.THREE,
        rendererOptions: { antialias: false },
        mouseControls: false,
        touchControls: false,
        gyroControls: false,
        minHeight: 200,
        minWidth: 200,
        scale: 1,
        scaleMobile: 1,
        color: readGroundColor(),
        backgroundColor: 0x000000,
        backgroundAlpha: 0,
        shininess: 30,
        waveHeight: 12,
        waveSpeed: 0.55,
        zoom: 0.85
      });
      if (!effect || typeof effect.destroy !== 'function') {
        stop();
        return false;
      }
      activeContainer = container;
      tuneTriangleContrast();
      var canvas = container.querySelector('canvas');
      if (canvas) {
        canvas.className = 'ambient-ground-vanta';
        canvas.style.opacity = '0.7';
      }
      return true;
    } catch (error) {
      console.warn('[Ground] Vanta initialization failed:', error);
      stop();
      return false;
    }
  }

    return { start: start, pause: pause, resume: resume, stop: stop, updateThemeColor: updateThemeColor };
  }

  var defaultInstance = createInstance();
  global.AmbientGroundVanta = {
    start: defaultInstance.start,
    pause: defaultInstance.pause,
    resume: defaultInstance.resume,
    stop: defaultInstance.stop,
    updateThemeColor: defaultInstance.updateThemeColor,
    createInstance: createInstance
  };
})(window);
