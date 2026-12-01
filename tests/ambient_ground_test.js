'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const source = fs.readFileSync(path.join(__dirname, '../wasm/platform/ambient_ground_vanta.js'), 'utf8');
const calls = {created: 0, destroyed: 0, disposed: 0, contextsLost: 0};
let lastOptions = null;
let themeAccent = '#36C98F';

function createContainer() {
  const canvas = {className: '', style: {}};
  return {
    firstChild: canvas,
    removed: 0,
    querySelector(selector) {
      assert.strictEqual(selector, 'canvas');
      return canvas;
    },
    removeChild(child) {
      assert.strictEqual(child, this.firstChild);
      this.firstChild = null;
      this.removed++;
    }
  };
}

const window = {
  THREE: {},
  getComputedStyle() {
    return {getPropertyValue(name) {
      assert.strictEqual(name, '--theme-accent');
      return themeAccent;
    }};
  },
  VANTA: {
    WAVES(options) {
      calls.created++;
      lastOptions = options;
      const material = {
        shininess: options.shininess,
        specular: {setRGB(r, g, b) { this.rgb = [r, g, b]; }}
      };
      const instance = {
        plane: {material},
        scene: {children: [
          {isAmbientLight: true, intensity: 0.9},
          {isPointLight: true, intensity: 0.9}
        ]},
        renderer: {
          dispose() { calls.disposed++; },
          forceContextLoss() { calls.contextsLost++; }
        },
        setOptions(options) { lastOptions.updated = options; },
        destroy() { calls.destroyed++; }
      };
      calls.lastEffect = instance;
      return instance;
    }
  }
};
const document = {body: {}};
vm.runInNewContext(source, {window, document, console});

const first = createContainer();
assert.strictEqual(window.AmbientGroundVanta.start(first), true);
assert.strictEqual(calls.created, 1);
assert.strictEqual(lastOptions.mouseControls, false);
assert.strictEqual(lastOptions.touchControls, false);
assert.strictEqual(lastOptions.gyroControls, false);
assert.strictEqual(lastOptions.color, 0x1C392D,
  'the Ground base color must be 70% less bright than the theme accent');
assert.strictEqual(lastOptions.backgroundAlpha, 0);
assert.strictEqual(lastOptions.shininess, 30);
assert.strictEqual(calls.lastEffect.plane.material.shininess, 30);
assert.strictEqual(calls.lastEffect.scene.children[0].intensity, 0.75,
  'the ambient light must be slightly reduced to increase triangle contrast');
assert.strictEqual(calls.lastEffect.scene.children[1].intensity, 0.9,
  'the original point-light intensity must remain unchanged');
assert.strictEqual(first.firstChild.style.opacity, '0.7',
  'the complete WebGL canvas must retain 70% opacity');

themeAccent = '#FF8C00';
window.AmbientGroundVanta.updateThemeColor();
assert.strictEqual(lastOptions.updated.color, 0x422C10,
  'the active effect must follow the theme accent at 30% brightness');

assert.strictEqual(window.AmbientGroundVanta.start(first), true);
assert.strictEqual(calls.created, 1, 'starting the active container must not create a second renderer');

const second = createContainer();
assert.strictEqual(window.AmbientGroundVanta.start(second), true);
assert.strictEqual(calls.destroyed, 1, 'switching containers must destroy the previous effect');
assert.strictEqual(calls.disposed, 1, 'switching containers must dispose the previous renderer');
assert.strictEqual(calls.contextsLost, 1, 'switching containers must release the previous WebGL context');
assert.strictEqual(first.firstChild, null, 'switching containers must remove the previous canvas');

window.AmbientGroundVanta.stop();
assert.strictEqual(calls.destroyed, 2);
assert.strictEqual(calls.disposed, 2);
assert.strictEqual(calls.contextsLost, 2);
assert.strictEqual(second.firstChild, null);

// The About preview gets a separate renderer instance. Destroying it must not
// tear down the full-screen ambient renderer owned by the default instance.
const mainContainer = createContainer();
const previewContainer = createContainer();
assert.strictEqual(window.AmbientGroundVanta.start(mainContainer), true);
const previewRenderer = window.AmbientGroundVanta.createInstance();
assert.strictEqual(previewRenderer.start(previewContainer), true);
assert.strictEqual(calls.created, 4);
previewRenderer.stop();
assert.strictEqual(calls.destroyed, 3);
assert.strictEqual(previewContainer.firstChild, null);
assert.ok(mainContainer.firstChild,
  'stopping the About preview must leave the main Ground renderer running');
window.AmbientGroundVanta.stop();
assert.strictEqual(calls.destroyed, 4);
assert.strictEqual(mainContainer.firstChild, null);
console.log('Ground ambient lifecycle and independent preview tests passed.');
