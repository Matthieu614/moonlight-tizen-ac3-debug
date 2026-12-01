'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');

const source = fs.readFileSync(
  path.join(__dirname, '../wasm/platform/ambient_pipelines_webgl.js'), 'utf8');

assert.match(source, /var TRAIL_RESET_FRAMES = 360;/,
  'Pipelines trails must have a finite maximum lifetime');
assert.match(source, /var fade = \[0, 0, 0, 0\.015\];/,
  'Pipelines trails must fade substantially between resets');
assert.match(source, /if \(tick % TRAIL_RESET_FRAMES === 0\)\s*\{\s*gl\.clearColor\(0, 0, 0, 0\);\s*gl\.clear\(gl\.COLOR_BUFFER_BIT\);/,
  'Pipelines must clear all residual trails periodically');
assert.match(source, /pipe\.speed = 1\.15 \+ random\(1\.65\);/,
  'Pipelines circles must move faster');
assert.match(source, /pipe\.radius = 18 \+ random\(12\);/,
  'Pipelines circles must be larger');
assert.match(source, /pipe\.ttl = 140 \+ random\(360\);/,
  'Pipelines circles must travel longer paths');

console.log('Pipelines motion and trail expiry tests passed.');
