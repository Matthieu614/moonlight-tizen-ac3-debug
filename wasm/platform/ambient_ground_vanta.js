/* Vanta.js Waves wrapper for the Ground ambient background. */
(function(global) {
  'use strict';

  var effect = null;
  var activeContainer = null;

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

  function stop() {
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

  function softenLighting(instance) {
    if (!instance) return;

    // Keep the theme accent as the surface color while suppressing the strong
    // white highlights produced by Vanta's default Phong lighting.
    if (instance.plane && instance.plane.material) {
      var material = instance.plane.material;
      material.shininess = 4;
      if (material.specular && typeof material.specular.setRGB === 'function') {
        material.specular.setRGB(0.035, 0.035, 0.035);
      }
    }

    if (instance.scene && instance.scene.children) {
      instance.scene.children.forEach(function(light) {
        if (light.isAmbientLight) light.intensity = 0.35;
        else if (light.isPointLight) light.intensity = 0.18;
      });
    }
  }

  function updateThemeColor() {
    if (effect && typeof effect.setOptions === 'function') {
      effect.setOptions({ color: readAccentColor() });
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
        mouseControls: false,
        touchControls: false,
        gyroControls: false,
        minHeight: 200,
        minWidth: 200,
        scale: 1,
        scaleMobile: 1,
        color: readAccentColor(),
        backgroundColor: 0x000000,
        backgroundAlpha: 0,
        shininess: 4,
        waveHeight: 12,
        waveSpeed: 0.55,
        zoom: 0.85
      });
      if (!effect || typeof effect.destroy !== 'function') {
        stop();
        return false;
      }
      softenLighting(effect);
      activeContainer = container;
      var canvas = container.querySelector('canvas');
      if (canvas) canvas.className = 'ambient-ground-vanta';
      return true;
    } catch (error) {
      console.warn('[Ground] Vanta initialization failed:', error);
      stop();
      return false;
    }
  }

  global.AmbientGroundVanta = {
    start: start,
    stop: stop,
    updateThemeColor: updateThemeColor
  };
})(window);
