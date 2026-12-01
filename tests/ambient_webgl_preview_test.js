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

// The canvas must expose an alpha channel so the application background can
// show through the areas where Pipelines has not drawn anything.
assert.match(pipelines,
  /getContext\('webgl2',\s*\{[^}]*alpha:\s*true[^}]*\}\)/,
  'Pipelines must request an alpha-enabled WebGL2 context');
assert.match(pipelines, /gl\.clearColor\(0,\s*0,\s*0,\s*0\)/,
  'Pipelines must clear to fully transparent pixels');

// About's preview must be initialized only after its destination view has
// completed the navigation switch, so WebGL measures a visible container.
assert.match(platform,
  /if\s*\(!isAboutView\)\s*updateAboutWebGLPreview\(false\);[\s\S]*?setTimeout\(\(\)\s*=>\s*\{\s*Navigation\.switch\(\);\s*if\s*\(isAboutView\)\s*updateAboutWebGLPreview\(true\);/,
  'the About WebGL preview must start after Navigation.switch()');
assert.match(platform,
  /var aboutWebGLPreviewRenderer = null;[\s\S]*?function stopAboutWebGLPreview\(\)[\s\S]*?aboutWebGLPreviewRenderer\.stop\(\);/,
  'About preview must own and destroy its independent renderer');
assert.match(platform,
  /function createAboutWebGLPreviewRenderer\(preset\)[\s\S]*?AmbientPipelinesWebGL\.createInstance\(\)[\s\S]*?AmbientGroundVanta\.createInstance\(\)[\s\S]*?AmbientCellsVanta\.createInstance\(\)/,
  'each supported WebGL background must provide an independent renderer instance');
assert.match(platform,
  /function updateAboutWebGLPreview\(active\)[\s\S]*?stopAboutWebGLPreview\(\);[\s\S]*?!ambientWebGL2Supported[\s\S]*?\['pipelines', 'ground', 'cells'\]/,
  'About preview must be limited to WebGL 2.0 ambient presets and own its lifecycle');
assert.doesNotMatch(platform.slice(platform.indexOf('function updateAboutWebGLPreview(active)'), platform.indexOf('function navigateSettingsView')),
  /AMBIENT_BACKGROUND_LIFECYCLE|deactivateAmbientBackground\(/,
  'About preview must not interfere with the full-screen ambient lifecycle');
assert.match(platform,
  /function startPreviewWhenReady\(attempt\)[\s\S]*?preview\.getBoundingClientRect\(\)[\s\S]*?aboutWebGLPreviewRenderer\.start\(preview\)[\s\S]*?preview\.querySelector\('canvas'\)[\s\S]*?attempt < 20/,
  'About preview must retry until its independent renderer successfully creates its canvas');
assert.match(platform,
  /function applyColorTheme\(theme\)[\s\S]*?updateAboutWebGLPreviewTheme\(\);/,
  'the independent About preview must follow live theme changes');
assert.match(platform,
  /function applyAmbientBackgroundPreset\(preset, persist\)[\s\S]*?aboutPreview\.hasAttribute\('data-preview-preset'\)[\s\S]*?updateAboutWebGLPreview\(true\);/,
  'changing the selected ambient preset must replace the preview without touching the main renderer');
for (const moduleName of ['ambient_pipelines_webgl.js', 'ambient_ground_vanta.js', 'ambient_cells_vanta.js']) {
  const moduleSource = fs.readFileSync(
    path.join(__dirname, '../wasm/platform/' + moduleName), 'utf8');
  assert.match(moduleSource, /function createInstance\(\)[\s\S]*?createInstance: createInstance/,
    moduleName + ' must expose isolated renderer instances');
}
assert.match(styles,
  /#systemInfoBtn\s*\{[\s\S]*?isolation:\s*isolate;[\s\S]*?background-color:\s*var\(--theme-surface\);/,
  'the system information button must isolate its own background layers');
assert.match(styles,
  /#systemInfoWebGLPreview\s*\{[\s\S]*?position:\s*absolute;[\s\S]*?inset:\s*0;/,
  'the preview canvas container must cover the entire button without margins');
assert.match(styles,
  /#systemInfoText\s*\{[\s\S]*?z-index:\s*2;/,
  'system information text must be layered above the WebGL preview');

console.log('Ambient WebGL transparency and preview tests passed.');
