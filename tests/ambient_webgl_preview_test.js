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
  /var lifecycle = AMBIENT_BACKGROUND_LIFECYCLE\[ambientBackgroundPreset\][\s\S]*?lifecycle\.deactivate\(\);[\s\S]*?setTimeout\(function\(\)\s*\{\s*startPreviewWhenReady\(0\);\s*\},\s*350\);/,
  'About preview must release the selected renderer before scheduling a replacement context');
assert.match(platform,
  /function startPreviewWhenReady\(attempt\)[\s\S]*?preview\.getBoundingClientRect\(\)[\s\S]*?var started = activateAmbientBackground\(preview\);[\s\S]*?preview\.querySelector\('canvas'\)[\s\S]*?attempt < 20/,
  'About preview must retry until a renderer successfully creates its canvas');
assert.match(platform,
  /function activateAmbientBackground\(target\)[\s\S]*?return lifecycle\.activate\(target \|\| null\) !== false;/,
  'ambient activation must expose renderer initialization success to the preview');
assert.match(styles,
  /#systemInfoBtn\s*\{[\s\S]*?background-color:\s*var\(--theme-surface\);/,
  'the system information card must retain its surface when the preview is stopped');

console.log('Ambient WebGL transparency and preview tests passed.');
