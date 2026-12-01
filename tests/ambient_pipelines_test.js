'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');

const source = fs.readFileSync(
  path.join(__dirname, '../wasm/platform/ambient_pipelines_webgl.js'), 'utf8');

assert.ok(source.includes('trailFramebuffers = [null, null]'),
  'Pipelines must keep trail history in ping-pong offscreen framebuffers');
assert.ok(source.includes('gl.RGBA8'),
  'Pipelines trail accumulation must use a predictable 8-bit target');
assert.ok(source.includes('if(peak<0.00784313725) trail=vec4(0.0);'),
  'Pipelines must explicitly clear residual pixels below the visibility threshold');
assert.ok(source.includes('Math.pow(0.5, elapsed / 2500)'),
  'Pipelines trail opacity must decay progressively using elapsed time');
assert.ok(source.includes('appendVertex(0, 0, 0, 0, 1, [0, 0, 0, 0])') &&
  source.includes('appendVertex(16, 0, height * 2, 0, -1, [0, 0, 0, 0])'),
  'Pipelines feedback texture coordinates must compensate for the screen-space Y flip');
assert.ok(source.includes('gl.bindFramebuffer(gl.FRAMEBUFFER, trailFramebuffers[writeIndex]);'),
  'Pipelines must decay into the alternate framebuffer rather than sampling and writing the same target');
assert.ok(source.includes('gl.deleteFramebuffer(trailFramebuffers[i])'),
  'Pipelines must release both framebuffer resources on stop');
assert.ok(source.includes('pipe.speed = 1.15 + random(1.65);'),
  'Pipelines movement speed must remain unchanged');
assert.ok(source.includes('pipe.radius = 30 + random(18);'),
  'Pipelines pipe size must remain unchanged');
assert.ok(source.includes('pipe.ttl = 420 + random(600);'),
  'Pipelines pipe lifetime must remain unchanged');

console.log('Pipelines finite trail-decay tests passed.');
