/* WebGL 2.0 renderer for the Symbols ambient background. */
(function(global) {
  'use strict';

  function createInstance() {

  var SYMBOLS = ['joystick', 'missing_controller', 'connected_tv'];
  // A 5x5 field adds five symbols while retaining the same horizontal density.
  var COUNT = 25;
  var canvas = null;
  var targetElement = null;
  var gl = null;
  var program = null;
  var vertexBuffer = null;
  var vertexArray = null;
  var texture = null;
  var frameHandle = 0;
  var paused = false;
  var pauseStartedAt = null;
  var active = false;
  var pendingStart = false;
  var startRequestId = 0;
  var lost = false;
  var fallbackCallback = null;
  var particles = [];
  var vertexData = new Float32Array(COUNT * 6 * 5);
  var lastWidth = 0;
  var lastHeight = 0;
  var startTime = 0;
  var positionLocation = -1;
  var uvLocation = -1;
  var alphaLocation = -1;
  var resolutionLocation = null;
  var colorLocation = null;
  var samplerLocation = null;
  var accent = [0.533, 0.965, 0.984];

  var vertexSource = '#version 300 es\nin vec2 a_position; in vec2 a_uv; in float a_alpha; uniform vec2 u_resolution; out vec2 v_uv; out float v_alpha; void main(){ vec2 p=(a_position/u_resolution)*2.0-1.0; gl_Position=vec4(p.x,-p.y,0.0,1.0); v_uv=a_uv; v_alpha=a_alpha; }';
  var fragmentSource = '#version 300 es\nprecision mediump float; in vec2 v_uv; in float v_alpha; uniform sampler2D u_texture; uniform vec3 u_color; out vec4 outColor; void main(){ float a=texture(u_texture,v_uv).a*v_alpha; outColor=vec4(u_color*a,a); }';

  function compile(type, source) {
    var shader = gl.createShader(type);
    if (!shader) return null;
    gl.shaderSource(shader, source);
    gl.compileShader(shader);
    if (!gl.getShaderParameter(shader, gl.COMPILE_STATUS)) {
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
      gl.deleteProgram(result);
      return null;
    }
    return result;
  }

  function readAccent() {
    var value = getComputedStyle(document.body).getPropertyValue('--theme-accent').trim();
    var match = /^#([0-9a-f]{6})$/i.exec(value);
    if (match) {
      var number = parseInt(match[1], 16);
      accent[0] = ((number >> 16) & 255) / 255;
      accent[1] = ((number >> 8) & 255) / 255;
      accent[2] = (number & 255) / 255;
      return;
    }
    var rgb = /^rgba?\(\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)/i.exec(value);
    if (rgb) {
      accent[0] = Number(rgb[1]) / 255;
      accent[1] = Number(rgb[2]) / 255;
      accent[2] = Number(rgb[3]) / 255;
    }
  }

  function createGlyphAtlas() {
    var glyphCanvas = document.createElement('canvas');
    glyphCanvas.width = 768;
    glyphCanvas.height = 256;
    var context = glyphCanvas.getContext('2d');
    if (!context) return false;
    context.clearRect(0, 0, glyphCanvas.width, glyphCanvas.height);
    context.fillStyle = '#fff';
    context.textAlign = 'center';
    context.textBaseline = 'middle';
    context.font = 'normal 400 190px "Material Symbols Outlined"';
    for (var i = 0; i < SYMBOLS.length; i++) {
      context.fillText(SYMBOLS[i], i * 256 + 128, 128, 236);
    }
    texture = gl.createTexture();
    if (!texture) return false;
    gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, true);
    // Keep the canvas' top-to-bottom row order. The quad already maps its
    // top edge to v=0; flipping the upload here turns every glyph upside down.
    gl.bindTexture(gl.TEXTURE_2D, texture);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, glyphCanvas);
    glyphCanvas.width = 0;
    glyphCanvas.height = 0;
    return gl.getError() === gl.NO_ERROR;
  }

  function hasLoadedLigatures() {
    var probe = document.createElement('canvas');
    var context = probe.getContext('2d');
    if (!context) return false;
    context.font = 'normal 400 190px "Material Symbols Outlined"';
    if ('textRendering' in context) context.textRendering = 'optimizeLegibility';
    for (var i = 0; i < SYMBOLS.length; i++) {
      // A real Material Symbol is a single glyph. If the font/ligature is
      // unavailable, the literal identifier is much wider than this bound.
      if (context.measureText(SYMBOLS[i]).width > 380) {
        probe.width = 0;
        probe.height = 0;
        return false;
      }
    }
    probe.width = 0;
    probe.height = 0;
    return true;
  }

  function easeIn(progress) {
    // CSS ease-in: cubic-bezier(0.42, 0, 1, 1). Invert x with a
    // bounded binary search, then evaluate the matching y coordinate.
    var low = 0;
    var high = 1;
    var t = progress;
    for (var i = 0; i < 12; i++) {
      t = (low + high) * 0.5;
      var inverse = 1 - t;
      var x = 3 * inverse * inverse * t * 0.42 +
              3 * inverse * t * t + t * t * t;
      if (x < progress) low = t;
      else high = t;
    }
    return 3 * (1 - t) * t * t + t * t * t;
  }

  function createParticles() {
    particles.length = 0;
    var cells = [];
    for (var i = 0; i < COUNT; i++) cells.push(i);
    for (var j = cells.length - 1; j > 0; j--) {
      var swap = Math.floor(Math.random() * (j + 1));
      var temp = cells[j];
      cells[j] = cells[swap];
      cells[swap] = temp;
    }
    for (var k = 0; k < COUNT; k++) {
      var cell = cells[k];
      var column = cell % 5;
      var row = Math.floor(cell / 5);
      var duration = 4 + Math.random() * 3;
      particles.push({
        cell: cell,
        symbol: Math.floor(Math.random() * SYMBOLS.length),
        x: ((column + 0.5) * 20 + (-5 + Math.random() * 10)) / 100,
        y: ((row + 0.5) * 20 + (-5 + Math.random() * 10)) / 100,
        size: (2.5 + Math.random() * 10.5) / 100,
        duration: duration,
        delay: -Math.random() * duration * 0.85
      });
    }
  }

  function recycleParticle(particle, now) {
    var start = Math.floor(Math.random() * COUNT);
    var cell = particle.cell;
    for (var offset = 0; offset < COUNT; offset++) {
      var candidate = (start + offset) % COUNT;
      var occupied = false;
      for (var i = 0; i < particles.length; i++) {
        var other = particles[i];
        if (other !== particle && other.cell === candidate) {
          occupied = true;
          break;
        }
      }
      if (!occupied) {
        cell = candidate;
        break;
      }
    }
    particle.cell = cell;
    var column = cell % 5;
    var row = Math.floor(cell / 5);
    particle.symbol = Math.floor(Math.random() * SYMBOLS.length);
    particle.x = ((column + 0.5) * 20 + (-5 + Math.random() * 10)) / 100;
    particle.y = ((row + 0.5) * 20 + (-5 + Math.random() * 10)) / 100;
    particle.size = (2.5 + Math.random() * 10.5) / 100;
    particle.duration = 4 + Math.random() * 3;
    particle.delay = 0;
    particle.restartedAt = now;
  }

  function resize() {
    if (!canvas) return;
    var bounds = targetElement ? targetElement.getBoundingClientRect() : null;
    var width = Math.max(1, bounds ? bounds.width : (window.innerWidth || document.documentElement.clientWidth || 1));
    var height = Math.max(1, bounds ? bounds.height : (window.innerHeight || document.documentElement.clientHeight || 1));
    var ratio = Math.min(1.5, window.devicePixelRatio || 1);
    var backingWidth = Math.max(1, Math.round(width * ratio));
    var backingHeight = Math.max(1, Math.round(height * ratio));
    if (backingWidth === lastWidth && backingHeight === lastHeight) return;
    lastWidth = backingWidth;
    lastHeight = backingHeight;
    canvas.width = backingWidth;
    canvas.height = backingHeight;
    gl.viewport(0, 0, backingWidth, backingHeight);
  }

  function writeQuad(offset, particle, width, height, scale, alpha) {
    var size = particle.size * width * scale;
    var cx = particle.x * width;
    var cy = particle.y * height;
    var half = size * 0.5;
    var x0 = cx - half, y0 = cy - half;
    var x1 = cx + half, y1 = cy + half;
    var u0 = particle.symbol / 3 + 1 / 768;
    var u1 = (particle.symbol + 1) / 3 - 1 / 768;
    var values = [
      x0,y0,u0,0,alpha, x1,y0,u1,0,alpha, x1,y1,u1,1,alpha,
      x0,y0,u0,0,alpha, x1,y1,u1,1,alpha, x0,y1,u0,1,alpha
    ];
    for (var i = 0; i < values.length; i++) vertexData[offset + i] = values[i];
  }

  function draw(now) {
    if (!active || paused || !gl || lost) return;
    resize();
    readAccent();
    var elapsed = (now - startTime) / 1000;
    var count = 0;
    for (var i = 0; i < particles.length; i++) {
      var particle = particles[i];
      var particleElapsed = particle.restartedAt === undefined
        ? elapsed - particle.delay
        : (now - particle.restartedAt) / 1000;
      var progress = particleElapsed / particle.duration;
      if (progress >= 1) {
        recycleParticle(particle, now);
        progress = 0;
      }
      var scale;
      var opacity;
      if (progress <= 0.9) {
        var phase = progress / 0.9;
        var eased = easeIn(phase);
        scale = 0.12 + (1.05 - 0.12) * eased;
        opacity = 0.12 * eased;
      } else {
        var endPhase = (progress - 0.9) / 0.1;
        var endEased = easeIn(endPhase);
        scale = 1.05 + (1.4 - 1.05) * endEased;
        opacity = 0.12 * (1 - endPhase);
      }
      writeQuad(count * 30, particle, lastWidth, lastHeight, scale, opacity);
      // Store atlas V coordinates in the per-vertex data; UVs are adjusted
      // by the fragment sampler through the atlas tile bounds.
      count++;
    }

    gl.clear(gl.COLOR_BUFFER_BIT);
    gl.useProgram(program);
    gl.uniform2f(resolutionLocation, lastWidth, lastHeight);
    gl.uniform3f(colorLocation, accent[0], accent[1], accent[2]);
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, texture);
    gl.uniform1i(samplerLocation, 0);
    gl.bindBuffer(gl.ARRAY_BUFFER, vertexBuffer);
    gl.bufferSubData(gl.ARRAY_BUFFER, 0, vertexData, 0, count * 30);
    gl.bindVertexArray(vertexArray);
    gl.drawArrays(gl.TRIANGLES, 0, count * 6);
    frameHandle = requestAnimationFrame(draw);
  }

  function release(loseContext) {
    active = false;
    paused = false;
    pauseStartedAt = null;
    if (frameHandle) cancelAnimationFrame(frameHandle);
    frameHandle = 0;
    if (canvas) canvas.removeEventListener('webglcontextlost', handleContextLost, false);
    if (gl && !lost) {
      if (vertexArray) gl.deleteVertexArray(vertexArray);
      if (vertexBuffer) gl.deleteBuffer(vertexBuffer);
      if (texture) gl.deleteTexture(texture);
      if (program) gl.deleteProgram(program);
      if (loseContext) {
        var extension = gl.getExtension('WEBGL_lose_context');
        if (extension) extension.loseContext();
      }
    }
    vertexArray = null;
    vertexBuffer = null;
    texture = null;
    program = null;
    if (canvas) {
      canvas.width = 0;
      canvas.height = 0;
      if (canvas.parentNode) canvas.parentNode.removeChild(canvas);
    }
    canvas = null;
    targetElement = null;
    gl = null;
    particles.length = 0;
    lastWidth = 0;
    lastHeight = 0;
  }

  function handleContextLost(event) {
    event.preventDefault();
    if (event.currentTarget !== canvas) return;
    lost = true;
    release(false);
    lost = false;
    if (typeof fallbackCallback === 'function') fallbackCallback();
  }

  function initializeRenderer(target) {
    targetElement = target;
    canvas = document.createElement('canvas');
    canvas.className = 'ambient-symbols-webgl';
    canvas.setAttribute('aria-hidden', 'true');
    canvas.style.cssText = 'position:absolute;top:0;right:0;bottom:0;left:0;width:100%;height:100%;display:block;pointer-events:none;';
    try {
      gl = canvas.getContext('webgl2', { alpha: true, antialias: true, premultipliedAlpha: true });
      if (!gl) {
        release(false);
        return false;
      }
      program = createProgram();
      vertexBuffer = gl.createBuffer();
      if (!program || !vertexBuffer || !createGlyphAtlas()) {
        release(true);
        return false;
      }
      positionLocation = gl.getAttribLocation(program, 'a_position');
      uvLocation = gl.getAttribLocation(program, 'a_uv');
      alphaLocation = gl.getAttribLocation(program, 'a_alpha');
      resolutionLocation = gl.getUniformLocation(program, 'u_resolution');
      colorLocation = gl.getUniformLocation(program, 'u_color');
      samplerLocation = gl.getUniformLocation(program, 'u_texture');
      if (positionLocation < 0 || uvLocation < 0 || alphaLocation < 0 ||
          !resolutionLocation || !colorLocation || !samplerLocation) {
        release(true);
        return false;
      }
      vertexArray = gl.createVertexArray();
      if (!vertexArray) {
        release(true);
        return false;
      }
      gl.bindVertexArray(vertexArray);
      gl.bindBuffer(gl.ARRAY_BUFFER, vertexBuffer);
      gl.bufferData(gl.ARRAY_BUFFER, vertexData.byteLength, gl.DYNAMIC_DRAW);
      gl.enableVertexAttribArray(positionLocation);
      gl.vertexAttribPointer(positionLocation, 2, gl.FLOAT, false, 20, 0);
      gl.enableVertexAttribArray(uvLocation);
      gl.vertexAttribPointer(uvLocation, 2, gl.FLOAT, false, 20, 8);
      gl.enableVertexAttribArray(alphaLocation);
      gl.vertexAttribPointer(alphaLocation, 1, gl.FLOAT, false, 20, 16);
      gl.bindVertexArray(null);
      gl.disable(gl.DEPTH_TEST);
      gl.enable(gl.BLEND);
      gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
      gl.clearColor(0, 0, 0, 0);
      canvas.addEventListener('webglcontextlost', handleContextLost, false);
      target.appendChild(canvas);
      createParticles();
      resize();
      startTime = performance.now();
      active = true;
      if (paused) pauseStartedAt = startTime;
      else frameHandle = requestAnimationFrame(draw);
      return true;
    } catch (error) {
      release(true);
      return false;
    }
  }

  function start(container, onFailure) {
    if (active || pendingStart) return true;
    if (!window.WebGL2RenderingContext || document.hidden) return false;
    var target = container || document.getElementById('ambient-symbols');
    if (!target || !document.fonts || typeof document.fonts.load !== 'function') return false;

    fallbackCallback = onFailure || null;
    pendingStart = true;
    var requestId = ++startRequestId;

    // Rasterize the Material Symbols ligatures only after the font is ready.
    document.fonts.load('normal 400 190px "Material Symbols Outlined"',
      'joystick missing_controller connected_tv').then(function(loadedFaces) {
        return document.fonts.ready.then(function() { return loadedFaces; });
      }).then(function(loadedFaces) {
        if (requestId !== startRequestId || !pendingStart) return;
        pendingStart = false;

        if (!loadedFaces || loadedFaces.length === 0 ||
            !document.fonts.check('normal 400 190px "Material Symbols Outlined"',
              'joystick missing_controller connected_tv') || !hasLoadedLigatures()) {
          targetElement = null;
          fallbackCallback = null;
          return;
        }

        if (!initializeRenderer(target) && typeof fallbackCallback === 'function') {
          var callback = fallbackCallback;
          fallbackCallback = null;
          callback();
        }
      }, function() {
        if (requestId !== startRequestId || !pendingStart) return;
        pendingStart = false;
        targetElement = null;
        // Do not create a broken atlas or expose literal ligature names.
        fallbackCallback = null;
      });

    return true;
  }

  function pause() {
    if (paused) return;
    paused = true;
    if (active) {
      pauseStartedAt = performance.now();
      if (frameHandle) cancelAnimationFrame(frameHandle);
      frameHandle = 0;
    }
  }

  function resume() {
    if (!paused) return;
    var now = performance.now();
    if (active && pauseStartedAt !== null) {
      var pausedDuration = Math.max(0, now - pauseStartedAt);
      startTime += pausedDuration;
      for (var i = 0; i < particles.length; i++) {
        if (typeof particles[i].restartedAt === 'number') particles[i].restartedAt += pausedDuration;
      }
    }
    pauseStartedAt = null;
    paused = false;
    if (active && gl && !lost && !frameHandle) frameHandle = requestAnimationFrame(draw);
  }

  function stop() {
    startRequestId++;
    pendingStart = false;
    release(true);
    fallbackCallback = null;
  }

    return {
      start: start,
      pause: pause,
      resume: resume,
      stop: stop,
      isActive: function() { return active && !!gl && !lost; }
    };
  }

  global.AmbientSymbolsWebGL = createInstance();
  global.AmbientSymbolsWebGLFactory = { createInstance: createInstance };
})(window);
