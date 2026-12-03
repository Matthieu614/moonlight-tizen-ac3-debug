'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');

const source = fs.readFileSync(path.join(__dirname, '../wasm/platform/index.js'), 'utf8');
const styles = fs.readFileSync(path.join(__dirname, '../wasm/static/css/style.css'), 'utf8');
const html = fs.readFileSync(path.join(__dirname, '../wasm/index.html'), 'utf8');
const liveHtml = html.replace(/<template\b[\s\S]*?<\/template>/g, '');

assert.match(source, /var ambientBackgroundStartupReady = false;/,
  'ambient backgrounds must remain gated during startup');
const activation = source.match(/function updateAmbientBackgroundActivation\(activate\) \{([\s\S]*?)\n\}/);
assert.ok(activation, 'ambient activation function must exist');
assert.match(activation[1], /activate = activate === true && ambientBackgroundStartupReady;/,
  'early UI restoration must not start ambient renderers');

const finish = source.match(/function finishInitialHostDiscovery\(\) \{([\s\S]*?)\n\}/);
assert.ok(finish, 'startup completion function must exist');
assert.match(finish[1],
  /initializeAmbientBackgroundSupport\(\)[\s\S]*?ambientBackgroundStartupReady = true;[\s\S]*?updateAmbientBackgroundActivation\(true\);/,
  'WebGL probing and background activation must wait for startup completion');
const discovery = source.match(/function runInitialHostDiscovery\(hasConfiguredHosts\) \{([\s\S]*?)\n\}/);
assert.ok(discovery, 'initial host discovery function must exist');
assert.match(discovery[1], /startPollingHosts\(\)[\s\S]*?finishInitialHostDiscovery\(\)/,
  'initial host status polling must finish before ambient startup is released');

assert.match(source, /function ensureAmbientBackgroundElement\(preset\)/,
  'background DOM must be created through the lazy template factory');
assert.match(source, /function removeAmbientBackgroundElement\(preset\)/,
  'background DOM must be removed through the lifecycle teardown helper');
const expected = {
  waves: 'ambient-trails', bubbles: 'ambient-bubbles', symbols: 'ambient-symbols',
  pipelines: 'ambient-pipelines', ground: 'ambient-ground', cells: 'ambient-cells'
};
for (const [preset, elementId] of Object.entries(expected)) {
  const templateLine = html.split('\n').find(line =>
    line.includes('ambient-template-' + preset));
  const directTemplate = templateLine &&
    templateLine.includes('<template id="ambient-template-' + preset + '">');
  const conditionalTemplate = templateLine &&
    templateLine.includes('if (!window._ambientWebGL2Supported)') &&
    templateLine.includes('document.write(');
  assert.ok(directTemplate || conditionalTemplate,
    preset + ' markup must remain inert in an HTML template during startup');
  assert.doesNotMatch(liveHtml, new RegExp('<div id="' + elementId + '" class='),
    preset + ' must not exist as a live element in the initial document');
  assert.match(source, new RegExp("ensureAmbientBackgroundElement\\('" + preset + "'\\)"),
    preset + ' must create its live DOM only when activated');
  assert.match(source, new RegExp("removeAmbientBackgroundElement\\('" + preset + "'\\)"),
    preset + ' DOM must be removed when deactivated');
}
const support = source.match(/function initializeAmbientBackgroundSupport\(\) \{([\s\S]*?)\n\}/);
assert.ok(support, 'WebGL capability detection must be deferred');
assert.match(support[0], /probeWebGLContext\('webgl2'\)/,
  'WebGL probing must occur only in the deferred support initializer');
const loader = source.match(/function loadAmbientBackgroundPreference\(\) \{([\s\S]*?)\n\}/);
assert.ok(loader, 'ambient preference loader must exist');
assert.doesNotMatch(loader[1], /probeWebGLContext|createElement\(['"]canvas['"]\)/,
  'preference loading must not create a canvas or WebGL context');

const ambientMenu = html.match(/<ul class="ambientBackgroundMenu[\s\S]*?<\/ul>/);
assert.ok(ambientMenu, 'ambient background menu must exist');
for (const preset of ['pipelines', 'ground', 'cells']) {
  assert.match(ambientMenu[0],
    new RegExp('data-value="' + preset + '"[^>]*style="display: none;"'),
    preset + ' must be hidden before WebGL2 support is confirmed');
}
for (const preset of ['waves', 'bubbles', 'symbols']) {
  assert.match(ambientMenu[0],
    new RegExp('data-value="' + preset + '"'),
    preset + ' must remain available because it has an HTML/CSS or SVG fallback');
}
assert.match(support[0],
  /AMBIENT_BACKGROUND_WEBGL_ONLY_PRESETS\.forEach\(function\(preset\)\s*\{[\s\S]*?option\.style\.display = ambientWebGL2Supported \? '' : 'none'/,
  'WebGL2-only presets must be shown only when WebGL2 is supported');

const cellsVisibility = styles.match(/#main-ui-layer\[data-ambient-background="cells"\]\.cells-active\.ambient-trails-ready \.cells-background \{([\s\S]*?)\n\}/);
assert.ok(cellsVisibility, 'Cells must wait for the startup-ready CSS gate');
assert.match(cellsVisibility[1], /opacity:\s*1;/,
  'Cells may become visible only after startup is ready');
console.log('Ambient startup lazy-creation tests passed.');
