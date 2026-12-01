'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const source = fs.readFileSync(
  path.join(__dirname, '../wasm/platform/ambient_cells_vanta.js'), 'utf8');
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
assert.strictEqual(lastOptions.size, 2.5);
assert.strictEqual(lastOptions.speed, 1.4);
assert.notStrictEqual(lastOptions.color1, lastOptions.color2,
  'Cells must use two distinct theme-derived colors');
assert.strictEqual(first.firstChild.className, 'ambient-cells-vanta');
assert.strictEqual(first.firstChild.style.opacity, '0.22',
  'the Cells canvas must remain subtle over the application background');

themeAccent = '#FF8C00';
window.AmbientCellsVanta.updateThemeColors();
assert.notStrictEqual(lastOptions.updated.color1, lastOptions.color1,
  'the brighter color must update when the selected theme changes');
assert.notStrictEqual(lastOptions.updated.color2, lastOptions.color2,
  'the darker color must update when the selected theme changes');

window.AmbientCellsVanta.stop();
assert.strictEqual(calls.destroyed, 1);
assert.strictEqual(calls.disposed, 1);
assert.strictEqual(calls.contextsLost, 1);
assert.strictEqual(first.firstChild, null,
  'stopping Cells must remove its canvas from the container');

assert.strictEqual(window.AmbientCellsVanta.start(null), false);
console.log('Cells ambient background tests passed.');
