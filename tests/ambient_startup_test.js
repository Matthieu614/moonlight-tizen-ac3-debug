'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');

const source = fs.readFileSync(
  path.join(__dirname, '../wasm/platform/index.js'), 'utf8');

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

console.log('Ambient startup gating tests passed.');
