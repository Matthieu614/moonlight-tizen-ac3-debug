'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const source = fs.readFileSync(
  path.join(__dirname, '../wasm/platform/ambient_cells_vanta.js'), 'utf8');
const indexSource = fs.readFileSync(
  path.join(__dirname, '../wasm/platform/index.js'), 'utf8');
const htmlSource = fs.readFileSync(
  path.join(__dirname, '../wasm/index.html'), 'utf8');
const calls = {created: 0, destroyed: 0, disposed: 0, contextsLost: 0};
let lastOptions = null;
let themeAccent = '#36C98F';

function createContainer() {
  const canvas = {className: '', style: {}};
  return {
    firstChild: canvas,
    querySelector(selector) {
      assert.strictEqual(selector, 'canvas');
      return canvas;
    },
    removeChild(child) {
      assert.strictEqual(child, this.firstChild);
      this.firstChild = null;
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
    CELLS(options) {
      calls.created++;
      lastOptions = options;
      return {
        renderer: {
          dispose() { calls.disposed++; },
          forceContextLoss() { calls.contextsLost++; }
        },
        setOptions(options) { lastOptions.updated = options; },
        destroy() { calls.destroyed++; }
      };
    }
  }
};
const document = {body: {}};
vm.runInNewContext(source, {window, document, console});

const first = createContainer();
assert.strictEqual(window.AmbientCellsVanta.start(first), true);
assert.strictEqual(calls.created, 1);
assert.strictEqual(lastOptions.mouseControls, false);
assert.strictEqual(lastOptions.touchControls, false);
assert.strictEqual(lastOptions.gyroControls, false);
assert.strictEqual(lastOptions.size, 3.0);
assert.strictEqual(lastOptions.speed, 1.4);
assert.strictEqual(lastOptions.scale, 3,
  'Cells must render at one ninth of the native pixel count');
assert.strictEqual(lastOptions.scaleMobile, 3,
  'the reduced render scale must also apply on mobile-class devices');
assert.strictEqual(lastOptions.color1, 0x72B69B,
  'the brighter Cells color must retain the active theme hue');
assert.strictEqual(lastOptions.color2, 0x1C362C,
  'the darker Cells color must retain the active theme hue');
assert.strictEqual(first.firstChild.className, 'ambient-cells-vanta');
assert.strictEqual(first.firstChild.style.opacity, '0.35',
  'the Cells canvas must remain subtle over the application background');

themeAccent = '#FF8C00';
window.AmbientCellsVanta.updateThemeColors();
assert.strictEqual(lastOptions.updated.color1, 0xCC995C,
  'the brighter color must follow the new theme hue');
assert.strictEqual(lastOptions.updated.color2, 0x745025,
  'the darker color must follow the new theme hue');

window.AmbientCellsVanta.stop();
assert.strictEqual(calls.destroyed, 1);
assert.strictEqual(calls.disposed, 1);
assert.strictEqual(calls.contextsLost, 1);
assert.strictEqual(first.firstChild, null,
  'stopping Cells must remove its canvas from the container');

assert.strictEqual(window.AmbientCellsVanta.start(null), false);

// A preview renderer must have isolated state and release only its own GPU
// resources when the About section is left.
const mainContainer = createContainer();
const previewContainer = createContainer();
assert.strictEqual(window.AmbientCellsVanta.start(mainContainer), true);
const previewRenderer = window.AmbientCellsVanta.createInstance();
assert.strictEqual(previewRenderer.start(previewContainer), true);
assert.strictEqual(calls.created, 3);
previewRenderer.stop();
assert.strictEqual(calls.destroyed, 2);
assert.strictEqual(previewContainer.firstChild, null);
assert.ok(mainContainer.firstChild,
  'stopping the About preview must leave the main Cells renderer running');
window.AmbientCellsVanta.stop();
assert.strictEqual(calls.destroyed, 3);
assert.strictEqual(mainContainer.firstChild, null);

assert.match(indexSource, /'cells': 'cells-active'/,
  'Cells must be registered as an ambient preset');
assert.match(indexSource, /cells:\s*\{\s*activate: activateAmbientCellsBackground,\s*deactivate: deactivateAmbientCellsBackground/,
  'Cells must participate in the common renderer lifecycle');
assert.match(indexSource,
  /const AMBIENT_BACKGROUND_WEBGL_ONLY_PRESETS = \['pipelines', 'ground', 'cells'\]/,
  'Cells must be classified as requiring WebGL 2.0');
assert.match(indexSource,
  /AMBIENT_BACKGROUND_WEBGL_ONLY_PRESETS\.indexOf\(ambientBackgroundPreset\) !== -1 &&\s*ambientWebGL2SupportChecked && !ambientWebGL2Supported/,
  'a selected WebGL-only preset, including Cells, must be rejected when WebGL 2.0 is unsupported');
assert.match(indexSource, /AmbientCellsVanta\.updateThemeColors\(\)/,
  'Cells colors must follow the selected Moonlight theme');
assert.match(htmlSource, /data-value="cells" data-i18n="Cells"/,
  'Cells must appear in the translated ambient background selector');
assert.match(fs.readFileSync(
  path.join(__dirname, '../wasm/static/vendor/vanta-cells-0.5.24.min.js'), 'utf8'),
/antialias:!1/,
'Cells must create its WebGL renderer without antialiasing');

assert.match(htmlSource, /static\/vendor\/three-r134\.min\.js[\s\S]*?static\/vendor\/vanta-cells-0\.5\.24\.min\.js[\s\S]*?platform\/ambient_cells_vanta\.js/,
  'Cells must reuse the existing local Three.js bundle and load its local Vanta effect');

const locales = ['de-DE', 'en-US', 'es-ES', 'fr-FR', 'it-IT', 'pt-BR', 'ru-RU'];
for (const locale of locales) {
  const dictionary = JSON.parse(fs.readFileSync(
    path.join(__dirname, '../wasm/static/locales/' + locale + '.json'), 'utf8'));
  assert.ok(dictionary.Cells, locale + ' must translate the Cells selector label');
}

console.log('Cells ambient background tests passed.');
