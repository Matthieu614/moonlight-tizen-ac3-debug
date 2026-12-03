/* WebGL 2.0 renderer for the Pipelines ambient background.
 * Port of the original circle-trail algorithm: each pipe deposits circular
 * rings, trails are accumulated and softly shaded, then faded over time.
 */
(function(global) {
  'use strict';

  function createInstance() {

  var PIPE_COUNT = 30;
  var TAU = Math.PI * 2;
  var TURN_AMOUNT = TAU / 8;
  var pipes = [];
  var canvas = null;
  var target = null;
  var gl = null;
  var program = null;
  var buffer = null;
  var trailTextures = [null, null];
  var trailFramebuffers = [null, null];
  var trailReadIndex = 0;
  var trailWidth = 0;
  var trailHeight = 0;
  var trailSamplerLocation = null;
  var decayLocation = null;
  var frame = 0;
  var tick = 0;
  var lastRenderTimestamp = 0;
  var active = false;
  var paused = false;
  var lost = false;
  var width = 1;
  var height = 1;
  var pixelRatio = 1;
  var positionLocation = -1;
  var localLocation = -1;
  var colorLocation = -1;
  var resolutionLocation = null;
  var renderModeLocation = null;
  var vertexData = new Float32Array((3 + PIPE_COUNT * 6) * 8);
  var accent = [0.0, 0.64, 0.78];
  var themeObserver = null;

  var vertexSource = '#version 300 es\nin vec2 a_position; in vec2 a_local; in vec4 a_color; uniform vec2 u_resolution; out vec2 v_local; out vec4 v_color; void main(){ vec2 p=a_position/u_resolution*2.0-1.0; gl_Position=vec4(p.x,-p.y,0.0,1.0); v_local=a_local; v_color=a_color; }';
  // A soft outer halo and a brighter, narrow circular ridge reproduce the
  // blurred-plus-sharp composition of the original two-canvas renderer.
  var fragmentSource = '#version 300 es\nprecision highp float; uniform float u_render_mode; uniform sampler2D u_trail_texture; uniform float u_decay; in vec2 v_local; in vec4 v_color; out vec4 outColor; void main(){ if(u_render_mode<0.5){ outColor=v_color; return; } if(u_render_mode>1.5){ vec4 trail=texture(u_trail_texture,v_local)*u_decay; float peak=max(max(trail.r,trail.g),max(trail.b,trail.a)); if(peak<0.00784313725) trail=vec4(0.0); outColor=trail; return; } float d=length(v_local); if(d>1.0) discard; float q=d-0.79; float halo=exp(-q*q*34.0); float ridge=exp(-q*q*420.0); float inner=1.0-smoothstep(0.55,0.80,d); vec3 shaded=mix(v_color.rgb*0.52,v_color.rgb*1.22,inner); shaded=mix(shaded,vec3(1.0),0.20*ridge); float a=v_color.a*(0.30*halo+0.70*ridge); outColor=vec4(shaded,a); }';

  function compile(type, source) {
    var shader = gl.createShader(type);
    if (!shader) return null;
    gl.shaderSource(shader, source);
    gl.compileShader(shader);
    if (!gl.getShaderParameter(shader, gl.COMPILE_STATUS)) {
      console.error('[Pipelines] Shader compilation failed:', gl.getShaderInfoLog(shader));
      gl.deleteShader(shader);
      return null;
    }
    return shader;
  }

  function createProgram() {
    var vertex = compile(gl.VERTEX_SHADER, vertexSource);
    var fragment = compile(gl.FRAGMENT_SHADER, fragmentSource);
    if (!vertex || !fragment) {
      if (vertex) gl.deleteShader(vertex);
      if (fragment) gl.deleteShader(fragment);
      return null;
    }
    var result = gl.createProgram();
    gl.attachShader(result, vertex);
    gl.attachShader(result, fragment);
    gl.linkProgram(result);
    gl.deleteShader(vertex);
    gl.deleteShader(fragment);
    if (!gl.getProgramParameter(result, gl.LINK_STATUS)) {
      console.error('[Pipelines] Program linking failed:', gl.getProgramInfoLog(result));
      gl.deleteProgram(result);
      return null;
    }
    return result;
  }

  function parseColor(value, fallback) {
    var match = /^#([0-9a-f]{6})$/i.exec(value);
    if (match) {
      var n = parseInt(match[1], 16);
      return [((n >> 16) & 255) / 255, ((n >> 8) & 255) / 255, (n & 255) / 255];
    }
    var rgb = /^rgba?\(\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)/i.exec(value);
    return rgb ? [Number(rgb[1]) / 255, Number(rgb[2]) / 255, Number(rgb[3]) / 255] : fallback;
  }

  function readTheme() {
    var style = getComputedStyle(document.body);
    accent = parseColor(style.getPropertyValue('--theme-accent').trim(), accent);
  }

  function colorForPipe(index, alpha) {
    var max = Math.max(accent[0], accent[1], accent[2]);
    var min = Math.min(accent[0], accent[1], accent[2]);
    var delta = max - min;
    var hue = 195;
    if (delta > 0.025) {
      if (max === accent[0]) hue = ((accent[1] - accent[2]) / delta) % 6;
      else if (max === accent[1]) hue = (accent[2] - accent[0]) / delta + 2;
      else hue = (accent[0] - accent[1]) / delta + 4;
      hue *= 60;
      if (hue < 0) hue += 360;
    }
    // Alternate complementary hues derived from the active theme accent.
    hue = (hue + (index % 2 ? 180 : 0)) % 360;
    var saturation = 0.86;
    var lightness = 0.70;
    var c = (1 - Math.abs(2 * lightness - 1)) * saturation;
    var h = hue / 60;
    var x = c * (1 - Math.abs(h % 2 - 1));
    var rgb = h < 1 ? [c,x,0] : h < 2 ? [x,c,0] : h < 3 ? [0,c,x] :
      h < 4 ? [0,x,c] : h < 5 ? [x,0,c] : [c,0,x];
    var m = lightness - c / 2;
    return [rgb[0] + m, rgb[1] + m, rgb[2] + m, alpha];
  }

  function random(max) { return Math.random() * max; }

  function initializePipe(pipe) {
    pipe.x = random(width);
    pipe.y = height * 0.5;
    pipe.direction = Math.random() < 0.5 ? Math.PI * 0.5 : TAU - Math.PI * 0.5;
    pipe.speed = 1.15 + random(1.65);
    pipe.life = 0;
    pipe.ttl = 420 + random(600);
    pipe.radius = 30 + random(18);
    pipe.colorIndex = Math.floor(random(60));
  }

  function resize() {
    var bounds = target.getBoundingClientRect();
    var nextWidth = Math.max(1, bounds.width || window.innerWidth || 1);
    var nextHeight = Math.max(1, bounds.height || window.innerHeight || 1);
    pixelRatio = Math.min(1.5, window.devicePixelRatio || 1);
    var backingWidth = Math.max(1, Math.round(nextWidth * pixelRatio));
    var backingHeight = Math.max(1, Math.round(nextHeight * pixelRatio));
    width = nextWidth;
    height = nextHeight;
    if (canvas.width === backingWidth && canvas.height === backingHeight) {
      gl.viewport(0, 0, backingWidth, backingHeight);
      return;
    }
    canvas.width = backingWidth;
    canvas.height = backingHeight;
    gl.viewport(0, 0, backingWidth, backingHeight);
    gl.clearColor(0, 0, 0, 0);
    gl.clear(gl.COLOR_BUFFER_BIT);
    for (var i = 0; i < pipes.length; i++) {
      pipes[i].x = Math.min(width, pipes[i].x);
      pipes[i].y = Math.min(height, pipes[i].y);
    }
  }

  function ensureTrailTargets() {
    if (trailWidth === canvas.width && trailHeight === canvas.height && trailFramebuffers[0] && trailFramebuffers[1]) return true;
    for (var i = 0; i < 2; i++) {
      if (!trailTextures[i]) trailTextures[i] = gl.createTexture();
      if (!trailFramebuffers[i]) trailFramebuffers[i] = gl.createFramebuffer();
      if (!trailTextures[i] || !trailFramebuffers[i]) return false;
      gl.bindTexture(gl.TEXTURE_2D, trailTextures[i]);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, canvas.width, canvas.height, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
      gl.bindFramebuffer(gl.FRAMEBUFFER, trailFramebuffers[i]);
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, trailTextures[i], 0);
      if (gl.checkFramebufferStatus(gl.FRAMEBUFFER) !== gl.FRAMEBUFFER_COMPLETE) {
        gl.bindFramebuffer(gl.FRAMEBUFFER, null);
        return false;
      }
      gl.clearColor(0, 0, 0, 0);
      gl.clear(gl.COLOR_BUFFER_BIT);
    }
    trailWidth = canvas.width; trailHeight = canvas.height; trailReadIndex = 0;
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    return true;
  }

  function appendVertex(offset, x, y, localX, localY, color) {
    vertexData[offset] = x;
    vertexData[offset + 1] = y;
    vertexData[offset + 2] = localX;
    vertexData[offset + 3] = localY;
    vertexData[offset + 4] = color[0];
    vertexData[offset + 5] = color[1];
    vertexData[offset + 6] = color[2];
    vertexData[offset + 7] = color[3];
  }

  function writeCircle(pipe, offset) {
    var r = pipe.radius;
    var envelope = Math.min(1, pipe.life / 18, (pipe.ttl - pipe.life) / 24);
    var color = colorForPipe(pipe.colorIndex, 0.125 * Math.max(0, envelope));
    var x0 = pipe.x - r, y0 = pipe.y - r;
    var x1 = pipe.x + r, y1 = pipe.y + r;
    appendVertex(offset,      x0, y0, -1, -1, color);
    appendVertex(offset + 8,  x1, y0,  1, -1, color);
    appendVertex(offset + 16, x1, y1,  1,  1, color);
    appendVertex(offset + 24, x0, y0, -1, -1, color);
    appendVertex(offset + 32, x1, y1,  1,  1, color);
    appendVertex(offset + 40, x0, y1, -1,  1, color);
  }

  function updatePipe(pipe) {
    pipe.life++;
    pipe.x += Math.cos(pipe.direction) * pipe.speed;
    pipe.y += Math.sin(pipe.direction) * pipe.speed;

    var turnPeriod = Math.max(1, Math.round(random(58)));
    var atGrid = !(Math.round(pipe.x) % 6) || !(Math.round(pipe.y) % 6);
    if (!(tick % turnPeriod) && atGrid) {
      pipe.direction = (pipe.direction + (Math.random() < 0.5 ? -TURN_AMOUNT : TURN_AMOUNT) + TAU) % TAU;
    }

    if (pipe.x > width) pipe.x = 0;
    else if (pipe.x < 0) pipe.x = width;
    if (pipe.y > height) pipe.y = 0;
    else if (pipe.y < 0) pipe.y = height;
    if (pipe.life > pipe.ttl) initializePipe(pipe);
  }

  function render(timestamp) {
    if (paused || !active || !gl || lost) { frame = 0; return; }
    var now = typeof timestamp === 'number' ? timestamp : performance.now();
    var elapsed = lastRenderTimestamp > 0 ? Math.max(0, now - lastRenderTimestamp) : (1000 / 60);
    lastRenderTimestamp = now;
    resize();
    readTheme();
    tick++;

    for (var i = 0; i < pipes.length; i++) {
      updatePipe(pipes[i]);
      writeCircle(pipes[i], (3 + i * 6) * 8);
    }

    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    gl.viewport(0, 0, canvas.width, canvas.height);
    gl.useProgram(program);
    gl.uniform2f(resolutionLocation, width, height);
    gl.bindBuffer(gl.ARRAY_BUFFER, buffer);

    // Use elapsed time rather than a fixed per-frame amount, so trails fade
    // consistently at 30/60/120 Hz and after temporary frame-rate drops.
    // A 2.5-second half-life plus a two-level cutoff makes every trace vanish
    // completely after roughly ten seconds. Only the accumulated trail texture
    // is affected; the current pipe heads are drawn afterwards at full strength.
    // Decay an off-screen RGBA8 trail texture and explicitly zero values below
    // two 8-bit levels. This prevents low-alpha pixels sticking at the buffer's
    // quantization floor. Live pipe heads are drawn after this pass.
    if (!ensureTrailTargets()) return;
    var fadeAlpha = 1 - Math.pow(0.5, elapsed / 2500);
    // The vertex shader flips Y for screen coordinates; invert texture V as
    // well so the feedback image remains in the same orientation every frame.
    appendVertex(0, 0, 0, 0, 1, [0, 0, 0, 0]);
    appendVertex(8, width * 2, 0, 2, 1, [0, 0, 0, 0]);
    appendVertex(16, 0, height * 2, 0, -1, [0, 0, 0, 0]);

    gl.bufferSubData(gl.ARRAY_BUFFER, 0, vertexData);
    gl.enableVertexAttribArray(positionLocation);
    gl.vertexAttribPointer(positionLocation, 2, gl.FLOAT, false, 32, 0);
    gl.enableVertexAttribArray(localLocation);
    gl.vertexAttribPointer(localLocation, 2, gl.FLOAT, false, 32, 8);
    gl.enableVertexAttribArray(colorLocation);
    gl.vertexAttribPointer(colorLocation, 4, gl.FLOAT, false, 32, 16);

    var writeIndex = 1 - trailReadIndex;
    gl.bindFramebuffer(gl.FRAMEBUFFER, trailFramebuffers[writeIndex]);
    gl.viewport(0, 0, canvas.width, canvas.height);
    gl.disable(gl.SCISSOR_TEST);
    gl.colorMask(true, true, true, true);
    gl.disable(gl.BLEND);
    gl.uniform1f(renderModeLocation, 2.0);
    gl.uniform1f(decayLocation, 1.0 - fadeAlpha);
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, trailTextures[trailReadIndex]);
    gl.uniform1i(trailSamplerLocation, 0);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    gl.enable(gl.BLEND);
    gl.uniform1f(renderModeLocation, 1.0);
    gl.blendFuncSeparate(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA, gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
    gl.drawArrays(gl.TRIANGLES, 3, PIPE_COUNT * 6);
    trailReadIndex = writeIndex;
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    gl.viewport(0, 0, canvas.width, canvas.height);
    gl.disable(gl.BLEND);
    gl.uniform1f(renderModeLocation, 3.0);
    gl.uniform1f(decayLocation, 1.0);
    gl.bindTexture(gl.TEXTURE_2D, trailTextures[trailReadIndex]);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    frame = requestAnimationFrame(render);
  }

  function pause() {
    if (paused) return;
    paused = true;
    if (frame) cancelAnimationFrame(frame);
    frame = 0;
    lastRenderTimestamp = 0;
  }

  function resume() {
    if (!paused) return;
    paused = false;
    lastRenderTimestamp = 0;
    if (active && gl && !lost && !frame && !document.hidden) {
      frame = requestAnimationFrame(render);
    }
  }

  function release(lose) {
    active = false;
    if (frame) cancelAnimationFrame(frame);
    frame = 0;
    lastRenderTimestamp = 0;
    if (themeObserver) themeObserver.disconnect();
    themeObserver = null;
    if (canvas) canvas.removeEventListener('webglcontextlost', onContextLost, false);
    if (gl && !lost) {
      if (buffer) gl.deleteBuffer(buffer);
      if (program) gl.deleteProgram(program);
      for (var i = 0; i < 2; i++) {
        if (trailTextures[i]) gl.deleteTexture(trailTextures[i]);
        if (trailFramebuffers[i]) gl.deleteFramebuffer(trailFramebuffers[i]);
      }
      if (lose) {
        var ext = gl.getExtension('WEBGL_lose_context');
        if (ext) ext.loseContext();
      }
    }
    if (canvas) {
      canvas.width = 0;
      canvas.height = 0;
      if (canvas.parentNode) canvas.parentNode.removeChild(canvas);
    }
    canvas = target = gl = program = buffer = null;
    trailTextures = [null, null]; trailFramebuffers = [null, null];
    trailWidth = trailHeight = 0; trailReadIndex = 0;
    pipes.length = 0;
  }

  function onContextLost(event) {
    event.preventDefault();
    if (event.currentTarget !== canvas) return;
    lost = true;
    release(false);
    lost = false;
  }

  function start(container) {
    if (active) return true;
    if (!global.WebGL2RenderingContext || document.hidden) return false;
    target = container || document.getElementById('ambient-pipelines');
    if (!target) return false;
    canvas = document.createElement('canvas');
    canvas.className = 'ambient-pipelines-webgl';
    canvas.setAttribute('aria-hidden', 'true');
    canvas.style.cssText = 'position:absolute;inset:0;width:100%;height:100%;display:block;pointer-events:none;';
    try {
      gl = canvas.getContext('webgl2', { alpha: true, antialias: true, premultipliedAlpha: false, preserveDrawingBuffer: true });
      if (!gl) { release(false); return false; }
      program = createProgram();
      buffer = gl.createBuffer();
      if (!program || !buffer) { release(true); return false; }
      positionLocation = gl.getAttribLocation(program, 'a_position');
      localLocation = gl.getAttribLocation(program, 'a_local');
      colorLocation = gl.getAttribLocation(program, 'a_color');
      resolutionLocation = gl.getUniformLocation(program, 'u_resolution');
      renderModeLocation = gl.getUniformLocation(program, 'u_render_mode');
      trailSamplerLocation = gl.getUniformLocation(program, 'u_trail_texture');
      decayLocation = gl.getUniformLocation(program, 'u_decay');
      if (positionLocation < 0 || localLocation < 0 || colorLocation < 0 || !resolutionLocation || !renderModeLocation || !trailSamplerLocation || !decayLocation) { release(true); return false; }
      gl.bindBuffer(gl.ARRAY_BUFFER, buffer);
      gl.bufferData(gl.ARRAY_BUFFER, vertexData.byteLength, gl.DYNAMIC_DRAW);
      gl.disable(gl.DEPTH_TEST);
      canvas.addEventListener('webglcontextlost', onContextLost, false);
      target.appendChild(canvas);
      readTheme();
      resize();
      pipes = [];
      for (var i = 0; i < PIPE_COUNT; i++) {
        var pipe = {};
        initializePipe(pipe);
        pipes.push(pipe);
      }
      themeObserver = new MutationObserver(readTheme);
      themeObserver.observe(document.body, { attributes: true, attributeFilter: ['data-color-theme'] });
      active = true;
      if (!paused) frame = requestAnimationFrame(render);
      return true;
    } catch (error) {
      console.error('[Pipelines] Renderer initialization failed:', error);
      release(true);
      return false;
    }
  }

  function stop() { release(true); }

    return { start: start, stop: stop, pause: pause, resume: resume, isActive: function() { return active && !!gl && !lost; } };
  }

  var defaultInstance = createInstance();
  global.AmbientPipelinesWebGL = {
    start: defaultInstance.start,
    stop: defaultInstance.stop,
    pause: defaultInstance.pause,
    resume: defaultInstance.resume,
    isActive: defaultInstance.isActive,
    createInstance: createInstance
  };
})(window);
