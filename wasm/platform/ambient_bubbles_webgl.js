/* WebGL 2.0 renderer for the Bubbles ambient background. */
(function(global) {
  'use strict';

  function createInstance() {

  var PARTICLE_COUNT = 18;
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
  var particles = [];
  var vertexData = new Float32Array(PARTICLE_COUNT * 6 * 6);
  var active = false;
  var pendingStart = false;
  var startRequestId = 0;
  var contextLost = false;
  var fallbackCallback = null;
  var lastWidth = 0;
  var lastHeight = 0;
  var positionLocation = -1;
  var uvLocation = -1;
  var alphaLocation = -1;
  var blurLocation = -1;
  var resolutionLocation = null;
  var colorLocation = null;
  var samplerLocation = null;
  var startTime = 0;
  var accent = [0.533, 0.965, 0.984];

  var vertexSource = '#version 300 es\nin vec2 a_position; in vec2 a_uv; in float a_alpha; in float a_blur; uniform vec2 u_resolution; out vec2 v_uv; out float v_alpha; out float v_blur; void main(){ vec2 p=(a_position/u_resolution)*2.0-1.0; gl_Position=vec4(p.x,-p.y,0.0,1.0); v_uv=a_uv; v_alpha=a_alpha; v_blur=a_blur; }';
  var fragmentSource = '#version 300 es\nprecision mediump float; in vec2 v_uv; in float v_alpha; in float v_blur; uniform sampler2D u_texture; uniform vec3 u_color; out vec4 outColor; void main(){ vec2 b=vec2(v_blur); float a=texture(u_texture,v_uv).a*0.36; a+=(texture(u_texture,v_uv+vec2(b.x,0.0)).a+texture(u_texture,v_uv-vec2(b.x,0.0)).a+texture(u_texture,v_uv+vec2(0.0,b.y)).a+texture(u_texture,v_uv-vec2(0.0,b.y)).a)*0.16; a*=v_alpha; outColor=vec4(u_color*a,a); }';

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

  function hasLoadedLigature() {
    var probe = document.createElement('canvas');
    var context = probe.getContext('2d');
    if (!context) return false;
    context.font = 'normal 400 190px "Material Symbols Outlined"';
    if ('textRendering' in context) context.textRendering = 'optimizeLegibility';
    var width = context.measureText('stadia_controller').width;
    probe.width = 0;
    probe.height = 0;
    // The ligature is a single controller glyph; a fallback text run is
    // substantially wider. Never rasterize that literal identifier.
    return width <= 380;
  }

  function createGlyphTexture() {
    var glyph = document.createElement('canvas');
    glyph.width = 256;
    glyph.height = 256;
    var context = glyph.getContext('2d');
    if (!context) return false;
    context.clearRect(0, 0, 256, 256);
    context.fillStyle = '#fff';
    context.textAlign = 'center';
    context.textBaseline = 'middle';
    context.font = 'normal 400 190px "Material Symbols Outlined"';
    if ('textRendering' in context) context.textRendering = 'optimizeLegibility';
    if (context.measureText('stadia_controller').width > 380) {
      glyph.width = 0;
      glyph.height = 0;
      return false;
    }
    context.fillText('stadia_controller', 128, 128, 236);
    gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, true);
    texture = gl.createTexture();
    if (!texture) return false;
    gl.bindTexture(gl.TEXTURE_2D, texture);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, glyph);
    glyph.width = 0;
    glyph.height = 0;
    return gl.getError() === gl.NO_ERROR;
  }

  function randomizeParticle(particle) {
    // Every new appearance gets an independent size and horizontal position.
    particle.size = 1 + Math.random() * 14;
    // Rise speed is inversely proportional to the gamepad size: small glyphs
    // cross the same vertical path much faster than large ones.
    particle.duration = particle.size * 1.2;
    particle.x = -0.05 + Math.random() * 1.05;
    // Larger gamepads are more opaque; opacity scales linearly with size.
    particle.opacity = 0.2 + ((particle.size - 1) / 14) * 0.5;
    particle.blur = Math.random() * 3;
    particle.rotation = Math.random() * 360;
    particle.direction = Math.random() < 0.5 ? -180 : 180;
  }

  function createParticles() {
    particles.length = 0;
    for (var i = 0; i < PARTICLE_COUNT; i++) {
      var particle = {};
      randomizeParticle(particle);
      // Stagger the initial particles along their paths. On subsequent
      // appearances, each particle is randomized again at the bottom.
      particle.cycleStart = -Math.random() * particle.duration;
      particles.push(particle);
    }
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

  function writeQuad(offset, cx, cy, size, rotation, alpha, blur, width, height) {
    var half = size * 0.5;
    var radians = rotation * Math.PI / 180;
    var cosine = Math.cos(radians);
    var sine = Math.sin(radians);
    var left = -half, right = half, top = -half, bottom = half;
    var x0 = left * cosine - top * sine + cx;
    var y0 = left * sine + top * cosine + cy;
    var x1 = right * cosine - top * sine + cx;
    var y1 = right * sine + top * cosine + cy;
    var x2 = right * cosine - bottom * sine + cx;
    var y2 = right * sine + bottom * cosine + cy;
    var x3 = left * cosine - bottom * sine + cx;
    var y3 = left * sine + bottom * cosine + cy;
    var blurRatio = Math.min(0.45, blur / Math.max(1, size));
    var values = [
      x0,y0,0,0,alpha,blurRatio, x1,y1,1,0,alpha,blurRatio, x2,y2,1,1,alpha,blurRatio,
      x0,y0,0,0,alpha,blurRatio, x2,y2,1,1,alpha,blurRatio, x3,y3,0,1,alpha,blurRatio
    ];
    for (var i = 0; i < values.length; i++) vertexData[offset + i] = values[i];
  }

  function draw(now) {
    if (!active || paused || !gl || contextLost) return;
    resize();
    readAccent();
    var width = lastWidth;
    var height = lastHeight;
    var elapsed = (now - startTime) / 1000;
    var count = 0;
    for (var i = 0; i < particles.length; i++) {
      var particle = particles[i];
      if (elapsed >= particle.cycleStart + particle.duration) {
        randomizeParticle(particle);
        particle.cycleStart = elapsed;
      }
      var progress = Math.max(0, Math.min(1, (elapsed - particle.cycleStart) / particle.duration));
      var cssSize = particle.size * width / 100;
      var x = particle.x * width + cssSize * 0.5;
      var startY = height + cssSize * 0.5;
      // Match the original CSS keyframe: the element starts at translateY(100%)
      // and ends at translateY(-30vh), relative to its bottom:0 anchor.
      // It therefore travels only about 30% of the viewport, not the full screen.
      var endY = height - cssSize * 0.5 - height * 0.3;
      var y = startY + (endY - startY) * progress;
      var rotation = particle.rotation + particle.direction * progress;
      var alpha = particle.opacity * (1 - progress);
      // Keep the glyph crisp for the first 70% of its travel. Blur is
      // introduced only during the final 30%, alongside its fade-out.
      var blur = progress > 0.7
        ? particle.blur + ((progress - 0.7) / 0.3) * 7
        : 0;
      writeQuad(count * 36, x, y, cssSize, rotation, alpha, blur, width, height);
      count++;
    }

    gl.clear(gl.COLOR_BUFFER_BIT);
    gl.useProgram(program);
    gl.uniform2f(resolutionLocation, width, height);
    gl.uniform3f(colorLocation, accent[0], accent[1], accent[2]);
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, texture);
    gl.uniform1i(samplerLocation, 0);
    gl.bindBuffer(gl.ARRAY_BUFFER, vertexBuffer);
    gl.bufferSubData(gl.ARRAY_BUFFER, 0, vertexData, 0, count * 36);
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
    if (gl && !contextLost) {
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
    contextLost = true;
    release(false);
    contextLost = false;
    if (typeof fallbackCallback === 'function') fallbackCallback();
  }

  function initializeRenderer(target) {
    targetElement = target;
    var createdCanvas = document.createElement('canvas');
    createdCanvas.className = 'ambient-bubbles-webgl';
    createdCanvas.setAttribute('aria-hidden', 'true');
    createdCanvas.style.cssText = 'position:absolute;top:0;right:0;bottom:0;left:0;width:100%;height:100%;display:block;pointer-events:none;';
    canvas = createdCanvas;
    try {
      gl = canvas.getContext('webgl2', { alpha: true, antialias: true, premultipliedAlpha: true });
      if (!gl) {
        release(false);
        return false;
      }
      program = createProgram();
      if (!program) {
        release(true);
        return false;
      }
      vertexBuffer = gl.createBuffer();
      if (!vertexBuffer || !createGlyphTexture()) {
        release(true);
        return false;
      }
      positionLocation = gl.getAttribLocation(program, 'a_position');
      uvLocation = gl.getAttribLocation(program, 'a_uv');
      alphaLocation = gl.getAttribLocation(program, 'a_alpha');
      blurLocation = gl.getAttribLocation(program, 'a_blur');
      resolutionLocation = gl.getUniformLocation(program, 'u_resolution');
      colorLocation = gl.getUniformLocation(program, 'u_color');
      samplerLocation = gl.getUniformLocation(program, 'u_texture');
      if (positionLocation < 0 || uvLocation < 0 || alphaLocation < 0 || blurLocation < 0 ||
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
      gl.vertexAttribPointer(positionLocation, 2, gl.FLOAT, false, 24, 0);
      gl.enableVertexAttribArray(uvLocation);
      gl.vertexAttribPointer(uvLocation, 2, gl.FLOAT, false, 24, 8);
      gl.enableVertexAttribArray(alphaLocation);
      gl.vertexAttribPointer(alphaLocation, 1, gl.FLOAT, false, 24, 16);
      gl.enableVertexAttribArray(blurLocation);
      gl.vertexAttribPointer(blurLocation, 1, gl.FLOAT, false, 24, 20);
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
    var target = container || document.getElementById('ambient-bubbles');
    if (!target || !document.fonts || typeof document.fonts.load !== 'function') return false;

    fallbackCallback = onFailure || null;
    pendingStart = true;
    var requestId = ++startRequestId;

    // Canvas text rasterization does not wait for CSS fonts. Load the exact
    // ligature before creating the glyph atlas, otherwise it becomes the
    // literal string "stadia_controller" inside the texture.
    document.fonts.load('normal 400 190px "Material Symbols Outlined"', 'stadia_controller')
      .then(function(loadedFaces) {
        return document.fonts.ready.then(function() { return loadedFaces; });
      }).then(function(loadedFaces) {
        if (requestId !== startRequestId || !pendingStart) return;
        pendingStart = false;

        if (!loadedFaces || loadedFaces.length === 0 ||
            !document.fonts.check('normal 400 190px "Material Symbols Outlined"', 'stadia_controller') ||
            !hasLoadedLigature()) {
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
        // Do not invoke the DOM fallback here: without the ligature font it
        // would expose the same literal text instead of a controller glyph.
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
    if (active && pauseStartedAt !== null) startTime += Math.max(0, now - pauseStartedAt);
    pauseStartedAt = null;
    paused = false;
    if (active && gl && !contextLost && !frameHandle) frameHandle = requestAnimationFrame(draw);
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
      isActive: function() { return active && !!gl && !contextLost; }
    };
  }

  global.AmbientBubblesWebGL = createInstance();
  global.AmbientBubblesWebGLFactory = { createInstance: createInstance };
})(window);
