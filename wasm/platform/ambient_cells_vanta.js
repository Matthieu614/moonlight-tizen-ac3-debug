/* Vanta.js Cells wrapper for the Cells ambient background. */
(function(global) {
  'use strict';

  function createInstance() {

  var effect = null;
  var activeContainer = null;
  var paused = false;
  var CANVAS_OPACITY = '0.35';
  var COLOR_SATURATION_FACTOR = 0.55;
  var MIN_COLOR_SATURATION = 0.28;
  var MAX_COLOR_SATURATION = 0.52;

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

  function clamp(value, minimum, maximum) {
    return Math.max(minimum, Math.min(maximum, value));
  }

  function rgbToHsl(color) {
    var red = ((color >> 16) & 0xff) / 255;
    var green = ((color >> 8) & 0xff) / 255;
    var blue = (color & 0xff) / 255;
    var maximum = Math.max(red, green, blue);
    var minimum = Math.min(red, green, blue);
    var delta = maximum - minimum;
    var hue = 0;
    var saturation = 0;
    var lightness = (maximum + minimum) / 2;

    if (delta > 0) {
      saturation = delta / (1 - Math.abs(2 * lightness - 1));
      if (maximum === red) {
        hue = ((green - blue) / delta) % 6;
      } else if (maximum === green) {
        hue = (blue - red) / delta + 2;
      } else {
        hue = (red - green) / delta + 4;
      }
      hue *= 60;
      if (hue < 0) hue += 360;
    }

    return {h: hue, s: saturation, l: lightness};
  }

  function hslToColor(hue, saturation, lightness) {
    var chroma = (1 - Math.abs(2 * lightness - 1)) * saturation;
    var section = hue / 60;
    var secondary = chroma * (1 - Math.abs(section % 2 - 1));
    var red = 0;
    var green = 0;
    var blue = 0;

    if (section < 1) {
      red = chroma; green = secondary;
    } else if (section < 2) {
      red = secondary; green = chroma;
    } else if (section < 3) {
      green = chroma; blue = secondary;
    } else if (section < 4) {
      green = secondary; blue = chroma;
    } else if (section < 5) {
      red = secondary; blue = chroma;
    } else {
      red = chroma; blue = secondary;
    }

    var offset = lightness - chroma / 2;
    red = Math.round((red + offset) * 255);
    green = Math.round((green + offset) * 255);
    blue = Math.round((blue + offset) * 255);
    return (red << 16) | (green << 8) | blue;
  }

  function readThemeColors() {
    var hsl = rgbToHsl(readAccentColor());
    var saturation = clamp(hsl.s * COLOR_SATURATION_FACTOR,
      MIN_COLOR_SATURATION, MAX_COLOR_SATURATION);
    return {
      color1: hslToColor(hsl.h, saturation, 0.72),
      color2: hslToColor(hsl.h, saturation, 0.16)
    };
  }

  function updateThemeColors() {
    if (effect && typeof effect.setOptions === 'function') {
      effect.setOptions(readThemeColors());
    }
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
        console.warn('[Cells] Could not destroy Vanta effect:', error);
      }
    }

    // Vanta cancels its animation loop and removes the canvas, but does not
    // dispose the WebGLRenderer or explicitly release its context.
    if (previousRenderer) {
      try {
        previousRenderer.dispose();
      } catch (error) {
        console.warn('[Cells] Could not dispose the WebGL renderer:', error);
      }
      try {
        if (typeof previousRenderer.forceContextLoss === 'function') {
          previousRenderer.forceContextLoss();
        }
      } catch (error) {
        console.warn('[Cells] Could not release the WebGL context:', error);
      }
    }

    if (previousContainer) {
      while (previousContainer.firstChild) {
        previousContainer.removeChild(previousContainer.firstChild);
      }
    }
  }

  function start(container) {
    if (!container || !global.THREE || !global.VANTA ||
        typeof global.VANTA.CELLS !== 'function') return false;

    if (effect && activeContainer === container) {
      updateThemeColors();
      return true;
    }

    stop();
    try {
      var themeColors = readThemeColors();
      effect = global.VANTA.CELLS({
        el: container,
        THREE: global.THREE,
        mouseControls: false,
        touchControls: false,
        gyroControls: false,
        minHeight: 200,
        minWidth: 200,
        scale: 3,
        scaleMobile: 3,
        color1: themeColors.color1,
        color2: themeColors.color2,
        size: 3.0,
        speed: 1.4,
        backgroundColor: 0x000000,
        backgroundAlpha: 0
      });

      if (!effect || typeof effect.destroy !== 'function') {
        stop();
        return false;
      }

      activeContainer = container;
      var canvas = container.querySelector('canvas');
      if (canvas) {
        canvas.className = 'ambient-cells-vanta';
        canvas.style.opacity = CANVAS_OPACITY;
      }
      return true;
    } catch (error) {
      console.warn('[Cells] Vanta initialization failed:', error);
      stop();
      return false;
    }
  }

    return { start: start, pause: pause, resume: resume, stop: stop, updateThemeColors: updateThemeColors };
  }

  var defaultInstance = createInstance();
  global.AmbientCellsVanta = {
    start: defaultInstance.start,
    pause: defaultInstance.pause,
    resume: defaultInstance.resume,
    stop: defaultInstance.stop,
    updateThemeColors: defaultInstance.updateThemeColors,
    createInstance: createInstance
  };
})(window);
