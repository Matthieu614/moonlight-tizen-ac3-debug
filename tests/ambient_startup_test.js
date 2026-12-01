'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');

const source = fs.readFileSync(
  path.join(__dirname, '../wasm/platform/index.js'), 'utf8');
const styles = fs.readFileSync(
  path.join(__dirname, '../wasm/static/css/style.css'), 'utf8');

assert.match(source, /var ambientBackgroundStartupReady = false;/,
  'ambient backgrounds must remain gated during startup');

const activation = source.match(/function updateAmbientBackgroundActivation\(activate\) \{([\s\S]*?)\n\}/);
assert.ok(activation, 'ambient activation function must exist');
assert.match(activation[1],
  /activate = activate === true && ambientBackgroundStartupReady;/,
  'early preference restoration or UI visibility must not start ambient renderers');

const finish = source.match(/function finishInitialHostDiscovery\(\) \{([\s\S]*?)\n\}/);
assert.ok(finish, 'startup completion function must exist');
assert.match(finish[1],
  /ambientBackgroundStartupReady = true;[\s\S]*?updateAmbientBackgroundActivation\(true\);/,
  'ambient backgrounds may start only after initial host checks and discovery finish');

const discovery = source.match(/function runInitialHostDiscovery\(hasConfiguredHosts\) \{([\s\S]*?)\n\}/);
assert.ok(discovery, 'initial host discovery function must exist');
assert.match(discovery[1],
  /startPollingHosts\(\)[\s\S]*?finishInitialHostDiscovery\(\)/,
  'initial host status polling must finish before ambient startup is released');

const cellsVisibility = styles.match(/#main-ui-layer\\[data-ambient-background=\"cells\"\\]\\.cells-active\\.ambient-trails-ready \\.cells-background \\{([\\s\\S]*?)\\n\\}/);
assert.ok(cellsVisibility,
  'Cells must wait for the same ambient startup-ready CSS gate as other backgrounds');
assert.match(cellsVisibility[1], /opacity:\\s*1;/,
  'Cells may become visible only after startup is ready');

console.log('Ambient startup gating tests passed.');
