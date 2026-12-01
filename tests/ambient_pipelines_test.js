'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');

const source = fs.readFileSync(
  path.join(__dirname, '../wasm/platform/ambient_pipelines_webgl.js'), 'utf8');

assert.doesNotMatch(source, /TRAIL_RESET_FRAMES|tick\\s*%\\s*\\w+\\s*===\\s*0/,
  'Pipelines must never perform periodic full-buffer trail resets');
assert.match(source, /var fadeAlpha = 1 - Math\\.pow\\(0\\.5, elapsed \\/ 10000\\);/,
  'Pipelines trails must use a frame-rate-independent ten-second half-life');
assert.match(source, /gl\\.blendFuncSeparate\\(gl\\.ZERO, gl\\.ONE_MINUS_SRC_ALPHA, gl\\.ZERO, gl\\.ONE_MINUS_SRC_ALPHA\\);/,
  'Pipelines must decay both retained framebuffer color and alpha');
assert.match(source, /lastRenderTimestamp = now;/,
  'Pipelines must measure elapsed render time for progressive fading');
assert.match(source, /pipe\\.speed = 1\\.15 \\+ random\\(1\\.65\\);/,
  'Pipelines circles must retain their increased movement speed');
assert.match(source, /pipe\\.radius = 30 \\+ random\\(18\\);/,
  'Pipelines circles must be substantially larger');
assert.match(source, /pipe\\.ttl = 420 \\+ random\\(600\\);/,
  'Pipelines circles must have much longer travel paths');
assert.match(source, /function createInstance\\(\\)[\\s\\S]*?createInstance: createInstance/,
  'Pipelines must expose isolated renderer instances for the About preview');

console.log('Pipelines motion, time-based trail-fade, and isolated-instance tests passed.');
