/* WebGL 2.0-only renderer for the Pipelines ambient background. */
(function(global) {
  'use strict';

  var PIPE_COUNT = 24;
  var TAU = Math.PI * 2;
  var TURN_AMOUNT = TAU / 8;
  var pipes = [];
  var canvas = null;
  var target = null;
  var gl = null;
  var program = null;
  var buffer = null;
  var frame = 0;
  var active = false;
  var lost = false;
  var width = 1;
  var height = 1;
  var pixelRatio = 1;
  var positionLocation = -1;
  var colorLocation = null;
  var resolutionLocation = null;
  var vertexData = new Float32Array((PIPE_COUNT * 6 + 3) * 8);
  var accent = [0.0, 0.64, 0.78];
  var background = [0.10, 0.11, 0.14];
  var themeObserver = null;

  var vertexSource = '#version 300 es\nin vec2 a_position; in vec2 a_local; in vec4 a_color; uniform vec2 u_resolution; out vec2 v_local; out vec4 v_color; void main(){ vec2 p=a_position/u_resolution*2.0-1.0; gl_Position=vec4(p.x,-p.y,0.0,1.0); v_local=a_local; v_color=a_color; }';
  var fragmentSource = '#version 300 es\nprecision highp float; in vec2 v_local; in vec4 v_color; out vec4 outColor; void main(){ float r=abs(v_local.x); float edge=1.0-smoothstep(0.82,1.0,r); float core=1.0-smoothstep(0.0,0.88,r); float highlight=0.72+0.28*core; vec3 rgb=mix(v_color.rgb*0.58,v_color.rgb*1.12,core); rgb=mix(rgb,vec3(1.0),0.16*core); outColor=vec4(rgb*highlight,v_color.a*edge); }';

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
    background = parseColor(style.getPropertyValue('--theme-background-dark').trim(), background);
  }

  function colorForPipe(index, alpha) {
    // Derive two complementary colors from the selected theme accent. Keeping
    // the same saturation and lightness makes the pair coherent while the
    // 180-degree hue rotation gives the pipes clear visual separation.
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

    // Achromatic accents use a stable cyan-blue starting hue; the second
    // color is still derived from it rather than from a fixed theme color.
    hue = (hue + (index % 2 ? 180 : 0)) % 360;
    var saturation = 0.86;
    var lightness = 0.72;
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
    pipe.speed = 1.8 + random(2.2);
    pipe.life = 0;
    pipe.ttl = 100 + random(300);
    pipe.radius = 12 + random(8);
    pipe.colorIndex = Math.floor(random(60));
    pipe.previousX = pipe.x;
    pipe.previousY = pipe.y;
  }

  function resize() {
    var bounds = target.getBoundingClientRect();
    var nextWidth = Math.max(1, bounds.width || window.innerWidth || 1);
    var nextHeight = Math.max(1, bounds.height || window.innerHeight || 1);
    pixelRatio = Math.min(1.5, window.devicePixelRatio || 1);
    var backingWidth = Math.max(1, Math.round(nextWidth * pixelRatio));
    var backingHeight = Math.max(1, Math.round(nextHeight * pixelRatio));
    if (canvas.width === backingWidth && canvas.height === backingHeight) return;
    width = nextWidth;
    height = nextHeight;
    canvas.width = backingWidth;
    canvas.height = backingHeight;
    gl.viewport(0, 0, backingWidth, backingHeight);
    for (var i = 0; i < pipes.length; i++) {
      pipes[i].x = Math.min(width, pipes[i].x);
      pipes[i].y = Math.min(height, pipes[i].y);
      pipes[i].previousX = pipes[i].x;
      pipes[i].previousY = pipes[i].y;
    }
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

  function writeSegment(index, pipe, offset) {
    var dx = pipe.x - pipe.previousX;
    var dy = pipe.y - pipe.previousY;
    var length = Math.sqrt(dx * dx + dy * dy) || 1;
    var half = pipe.radius * 0.5;
    var nx = -dy / length * half;
    var ny = dx / length * half;
    var color = colorForPipe(pipe.colorIndex, 0.94);
    var x0 = pipe.previousX + nx, y0 = pipe.previousY + ny;
    var x1 = pipe.x + nx, y1 = pipe.y + ny;
    var x2 = pipe.x - nx, y2 = pipe.y - ny;
    var x3 = pipe.previousX - nx, y3 = pipe.previousY - ny;
    // Local X describes the circular cross-section. The fragment shader
    // creates a soft radial edge and a subtle longitudinal highlight.
    appendVertex(offset, x0, y0, 1, 0, color);
    appendVertex(offset + 8, x1, y1, 1, 1, color);
    appendVertex(offset + 16, x2, y2, -1, 1, color);
    appendVertex(offset + 24, x0, y0, 1, 0, color);
    appendVertex(offset + 32, x2, y2, -1, 1, color);
    appendVertex(offset + 40, x3, y3, -1, 0, color);
  }

  function updatePipe(pipe) {
    pipe.previousX = pipe.x;
    pipe.previousY = pipe.y;
    pipe.life++;
    pipe.x += Math.cos(pipe.direction) * pipe.speed;
    pipe.y += Math.sin(pipe.direction) * pipe.speed;

    var turnRange = 58;
    var turnPeriod = Math.max(1, Math.round(random(turnRange)));
    var atGrid = !(Math.round(pipe.x) % 6) || !(Math.round(pipe.y) % 6);
    if (atGrid && Math.random() < 1 / turnPeriod) {
      pipe.direction = (pipe.direction + (Math.random() < 0.5 ? -TURN_AMOUNT : TURN_AMOUNT) + TAU) % TAU;
    }

    // Wrap coordinates in-place; the original sample only changed local
    // parameters here, leaving the actual pipe position outside the canvas.
    if (pipe.x > width) pipe.x = 0;
    else if (pipe.x < 0) pipe.x = width;
    if (pipe.y > height) pipe.y = 0;
    else if (pipe.y < 0) pipe.y = height;

    if (pipe.life > pipe.ttl) initializePipe(pipe);
  }

  function render() {
    if (!active || !gl || lost) return;
    resize();
    readTheme();
    var count = 0;
    for (var i = 0; i < pipes.length; i++) {
      var pipe = pipes[i];
      updatePipe(pipe);
      writeSegment(i, pipe, (count * 6 + 3) * 8);
      count++;
    }

    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    gl.viewport(0, 0, canvas.width, canvas.height);
    gl.useProgram(program);
    gl.uniform2f(resolutionLocation, width, height);
    gl.bindBuffer(gl.ARRAY_BUFFER, buffer);

    // Fade accumulated trails with one oversized triangle. A two-triangle
    // fullscreen quad can expose a diagonal blend seam on some TV GPUs.
    var fadeColor = [background[0] * 0.18, background[1] * 0.18, background[2] * 0.18, 0.035];
    appendVertex(0, 0, 0, 0, 0, fadeColor);
    appendVertex(8, width * 2, 0, 0, 0, fadeColor);
    appendVertex(16, 0, height * 2, 0, 0, fadeColor);
    gl.bufferSubData(gl.ARRAY_BUFFER, 0, vertexData);
    gl.enableVertexAttribArray(positionLocation);
    gl.vertexAttribPointer(positionLocation, 2, gl.FLOAT, false, 32, 0);
    gl.enableVertexAttribArray(gl.getAttribLocation(program, 'a_local'));
    gl.vertexAttribPointer(gl.getAttribLocation(program, 'a_local'), 2, gl.FLOAT, false, 32, 8);
    gl.enableVertexAttribArray(colorLocation);
    gl.vertexAttribPointer(colorLocation, 4, gl.FLOAT, false, 32, 16);
    gl.enable(gl.BLEND);
    gl.blendFunc(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    gl.blendFunc(gl.SRC_ALPHA, gl.ONE);
    gl.drawArrays(gl.TRIANGLES, 3, count * 6);
    frame = requestAnimationFrame(render);
  }

  function release(lose) {
    active = false;
    if (frame) cancelAnimationFrame(frame);
    frame = 0;
    if (themeObserver) themeObserver.disconnect();
    themeObserver = null;
    if (gl && !lost) {
      if (buffer) gl.deleteBuffer(buffer);
      if (program) gl.deleteProgram(program);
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
    pipes.length = 0;
  }

  function onContextLost(event) {
    event.preventDefault();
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
      colorLocation = gl.getAttribLocation(program, 'a_color');
      resolutionLocation = gl.getUniformLocation(program, 'u_resolution');
      var localLocation = gl.getAttribLocation(program, 'a_local');
      if (positionLocation < 0 || localLocation < 0 || colorLocation < 0 || !resolutionLocation) { release(true); return false; }
      gl.bindBuffer(gl.ARRAY_BUFFER, buffer);
      gl.bufferData(gl.ARRAY_BUFFER, vertexData.byteLength, gl.DYNAMIC_DRAW);
      gl.disable(gl.DEPTH_TEST);
      gl.clearColor(0, 0, 0, 0);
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
      frame = requestAnimationFrame(render);
      return true;
    } catch (error) {
      console.error('[Pipelines] Renderer initialization failed:', error);
      release(true);
      return false;
    }
  }

  function stop() { release(true); }

  global.AmbientPipelinesWebGL = {
    start: start,
    stop: stop,
    isActive: function() { return active && !!gl && !lost; }
  };
})(window);
