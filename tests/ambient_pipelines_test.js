'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');

const source = fs.readFileSync(
  path.join(__dirname, '../wasm/platform/ambient_pipelines_webgl.js'), 'utf8');

assert.doesNotMatch(source, /TRAIL_RESET_FRAMES/,
  'Pipelines must never perform periodic full-buffer trail resets');
assert.ok(source.includes('var fadeAlpha = 1 - Math.pow(0.5, elapsed / 10000);'),
  'Pipelines trails must use a frame-rate-independent ten-second half-life');
assert.ok(source.includes('gl.blendFuncSeparate(gl.ZERO, gl.ONE_MINUS_SRC_ALPHA, gl.ZERO, gl.ONE_MINUS_SRC_ALPHA);'),
  'Pipelines must decay both retained framebuffer color and alpha');
assert.ok(source.includes('lastRenderTimestamp = now;'),
  'Pipelines must measure elapsed render time for progressive fading');
assert.ok(source.includes('pipe.speed = 1.15 + random(1.65);'),
  'Pipelines circles must retain their increased movement speed');
assert.ok(source.includes('pipe.radius = 30 + random(18);'),
  'Pipelines circles must be substantially larger');
assert.ok(source.includes('pipe.ttl = 420 + random(600);'),
  'Pipelines circles must have much longer travel paths');
assert.ok(source.includes('createInstance: createInstance'),
  'Pipelines must expose isolated renderer instances for the About preview');

console.log('Pipelines motion, time-based trail-fade, and isolated-instance tests passed.');
