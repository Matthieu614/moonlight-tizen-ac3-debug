'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');

const pipelines = fs.readFileSync(
  path.join(__dirname, '../wasm/platform/ambient_pipelines_webgl.js'), 'utf8');
const platform = fs.readFileSync(
  path.join(__dirname, '../wasm/platform/index.js'), 'utf8');
const styles = fs.readFileSync(
  path.join(__dirname, '../wasm/static/css/style.css'), 'utf8');
const html = fs.readFileSync(
  path.join(__dirname, '../wasm/index.html'), 'utf8');

// Only backgrounds with real HTML/CSS fallbacks remain selectable without WebGL2.
assert.match(platform,
  /const AMBIENT_BACKGROUND_WEBGL_ONLY_PRESETS = \['pipelines', 'ground', 'cells'\]/,
  'Pipelines, Ground and Cells must be classified as WebGL-only');
assert.match(platform,
  /AMBIENT_BACKGROUND_WEBGL_ONLY_PRESETS\.forEach\(function\(preset\)[\s\S]*?option\.style\.display = ambientWebGL2Supported \? '' : 'none'/,
  'The menu must hide every WebGL-only preset when WebGL2 is unavailable');
assert.match(platform,
  /AMBIENT_BACKGROUND_WEBGL_ONLY_PRESETS\.indexOf\(ambientBackgroundPreset\) !== -1/,
  'A saved WebGL-only preset must be replaced when WebGL2 is unavailable');
for (const preset of ['waves', 'bubbles', 'symbols']) {
  const option = html.match(new RegExp('<li class="mdl-menu__item" data-value="' + preset + '"[^>]*>'));
  assert.ok(option, preset + ' must exist in the ambient background menu');
  assert.doesNotMatch(option[0], /style="[^"]*display\s*:\s*none/,
    preset + ' must remain visible in the menu without WebGL2');
}
for (const preset of ['pipelines', 'ground', 'cells']) {
  const option = html.match(new RegExp('<li class="mdl-menu__item" data-value="' + preset + '"[^>]*>'));
  assert.ok(option, preset + ' must exist in the ambient background menu');
  assert.match(option[0], /style="display:\s*none;"/,
    preset + ' must start hidden until WebGL2 capability is confirmed');
}

assert.match(pipelines,
  /getContext\('webgl2',\s*\{[^}]*alpha:\s*true[^}]*\}\)/,
  'Pipelines must request an alpha-enabled WebGL2 context');
assert.match(pipelines, /gl\.clearColor\(0,\s*0,\s*0,\s*0\)/,
  'Pipelines must clear to fully transparent pixels');

assert.match(platform,
  /Navigation\.push\(view\);[\s\S]*?var isAboutView = view === Views\.AboutSettings;[\s\S]*?updateAboutWebGLPreview\(isAboutView\);[\s\S]*?setTimeout\(\(\) => Navigation\.switch\(\), 250\);/,
  'The About preview must be requested when its view is pushed, with renderer startup deferred until layout is ready');
assert.match(platform,
  /var aboutWebGLPreviewRenderer = null;[\s\S]*?function stopAboutWebGLPreview\(\)[\s\S]*?aboutWebGLPreviewRenderer\.stop\(\);/,
  'About preview must own and stop its renderer');
assert.match(platform,
  /function createAboutWebGLPreviewRenderer\(preset\)[\s\S]*?Ambient' \+ moduleName \+ 'WebGLFactory'[\s\S]*?typeof candidates\[i\]\.createInstance === 'function'[\s\S]*?return candidates\[i\]\.createInstance\(\)/,
  'About preview renderers must be discovered dynamically by preset name');

const factoryStart = platform.indexOf('function createAboutWebGLPreviewRenderer(preset)');
const factoryEnd = platform.indexOf('function updateAboutWebGLPreviewTheme', factoryStart);
assert.ok(factoryStart >= 0 && factoryEnd > factoryStart,
  'About preview renderer factory must exist');
const factory = platform.slice(factoryStart, factoryEnd);
assert.match(factory,
  /replace\(\/\(\^\|\[-_\]\)\(\[a-z\]\)\/g/,
  'New ambient preset names must map to renderer globals without editing a preset switch');
assert.match(factory,
  /typeof candidates\[i\]\.createInstance === 'function'/,
  'Every discovered renderer must provide an isolated createInstance factory');

const updateStart = platform.indexOf('function updateAboutWebGLPreview(active)');
const updateEnd = platform.indexOf('function navigateSettingsView', updateStart);
assert.ok(updateStart >= 0 && updateEnd > updateStart,
  'About preview lifecycle function must exist');
const update = platform.slice(updateStart, updateEnd);
assert.match(update,
  /!ambientBackgroundPreset \|\| ambientBackgroundPreset === 'none'/,
  'Preview eligibility must not depend on a hard-coded preset whitelist');
assert.match(update,
  /aboutWebGLPreviewRenderer\.start\(preview\)[\s\S]*?preview\.querySelector\('canvas'\)[\s\S]*?attempt < 60/,
  'The About preview must retry until its renderer creates a canvas');
assert.doesNotMatch(update, /!ambientWebGL2Supported/,
  'The preview must not be blocked by a deferred capability flag after the view is ready');
assert.ok(platform.includes('var aboutWebGLPreviewRequested = false;') &&
  platform.includes('aboutWebGLPreviewRequested = active === true;') &&
  platform.includes('if (aboutWebGLPreviewRequested)'),
  'The preview request must survive an asynchronous ambient-preference load');

assert.match(platform,
  /function applyColorTheme\(theme\)[\s\S]*?updateAboutWebGLPreviewTheme\(\);/,
  'The About preview must follow live theme changes');
assert.match(platform,
  /function applyAmbientBackgroundPreset\(preset, persist\)[\s\S]*?if\s*\(aboutWebGLPreviewRequested\)[\s\S]*?updateAboutWebGLPreview\(true\);/,
  'Changing the selected preset must replace the About preview even before its preference is loaded');

for (const moduleName of [
  'ambient_waves_webgl.js', 'ambient_bubbles_webgl.js', 'ambient_symbols_webgl.js',
  'ambient_pipelines_webgl.js', 'ambient_ground_vanta.js', 'ambient_cells_vanta.js'
]) {
  const moduleSource = fs.readFileSync(
    path.join(__dirname, '../wasm/platform/' + moduleName), 'utf8');
  assert.match(moduleSource, /function createInstance\(\)[\s\S]*?createInstance: createInstance/,
    moduleName + ' must expose isolated renderer instances');
}
assert.match(factory, /replace\(\/\(\^\|\[-_\]\)\(\[a-z\]\)\/g/,
  'New ambient preset names must map to renderer globals without editing a preset switch');
assert.match(factory, /typeof candidates\[i\]\.createInstance === 'function'/,
  'Every discovered renderer must provide an isolated createInstance factory');
assert.doesNotMatch(factory, /Ambient(?:Waves|Bubbles|Symbols)WebGL\.start|Ambient(?:Waves|Bubbles|Symbols)WebGL\.stop/,
  'The About preview must never start or stop a full-screen singleton renderer');
assert.match(styles,
  /#systemInfoBtn\s*\{[\s\S]*?isolation:\s*isolate;[\s\S]*?background-color:\s*var\(--theme-surface\);/,
  'The system information button must isolate its background layers');
assert.match(styles,
  /#systemInfoWebGLPreview\s*\{[\s\S]*?position:\s*absolute;[\s\S]*?z-index:\s*0;[\s\S]*?top:\s*-15px;[\s\S]*?bottom:\s*-12px;/,
  'The generic ambient preview must retain the master layout across the card');
assert.match(styles,
  /#systemInfoWebGLPreview\[data-preview-preset="waves"\]\s*\{[\s\S]*?height:\s*25%;/,
  'Waves must remain restricted to the intentional lower-quarter strip');
assert.doesNotMatch(styles, /#systemInfoWebGLPreview::after/,
  'An overlay must not be composited above the animated preview');
assert.match(styles,
  /#systemInfoText\s*\{[\s\S]*?z-index:\s*2;/,
  'System information text must be layered above the WebGL preview');

console.log('Ambient WebGL transparency and all About preview tests passed.');
