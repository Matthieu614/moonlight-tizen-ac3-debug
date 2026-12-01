/* Recreates the launch presentation in the WebApp with a shorter final hold.
 * The Python generator in res/generate-launch-screen.py is the source of truth
 * for geometry, timing, starfield physics and the deterministic random seed.
 */
(function() {
  'use strict';

  var FPS = 60;
  var TOTAL_FRAMES = 396; // 6.6 seconds: shorten the original presentation by 2 seconds.
  var ANIMATED_FRAME_COUNT = 336;
  // Keep a barely perceptible star drift after the logo settles, rather than
  // freezing the background during the final hold and UI hand-off.
  var STAR_HOLD_SPEED = 0.225;
  var SECTOR_INTERVAL_FRAMES = 18;
  var SECTOR_FADE_FRAMES = 18;
  var SECTOR_PHASE_FRAMES = 144;
  var SETTLE_FRAMES = 72;
  var DOLBY_LOGO_FADE_START_FRAME = 246;
  var DOLBY_LOGO_FADE_IN_FRAMES = 30;

  var FRAME_WIDTH = 1280;
  var FRAME_HEIGHT = 720;
  var STAR_COUNT = 2000;
  var STAR_SPEED = 12.5;
  var STAR_SPEED_PEAK = 15.0;
  var STAR_ACCELERATION_FRAMES = 16;
  var STAR_DECEL_LOG_STRENGTH = 2.5;
  var STAR_TRAIL_MAX_LENGTH = 30.0;
  var STAR_TRAIL_RADIAL_FRACTION = 0.075;
  var STAR_TRAIL_MAX_OPACITY = 0.22;
  var STAR_TRAIL_MIN_SPEED = 0.175;
  var MAX_STAR_DEPTH = 1500.0;
  var STAR_MIN_OPACITY = 0.15;
  var STAR_DEPTH_OPACITY_POWER = 1.3;
  var STARFIELD_SEED = 0x4D4F4F4E;
  var LOGO_CENTER_X = 639.84;
  var LOGO_CENTER_Y = 274.84;

  function createPythonRandom(seed) {
    // CPython random.Random integer seeding + MT19937 random() conversion.
    var mt = new Array(624);
    mt[0] = 19650218;
    for (var i = 1; i < 624; i++) {
      var previous = mt[i - 1];
      mt[i] = (Math.imul(1812433253, previous ^ (previous >>> 30)) + i) >>> 0;
    }

    var key = [seed >>> 0];
    var index = 1;
    var keyIndex = 0;
    for (var k = Math.max(624, key.length); k > 0; k--) {
      var prior = mt[index - 1];
      var mixed = mt[index] ^ Math.imul(prior ^ (prior >>> 30), 1664525);
      mt[index] = (mixed + key[keyIndex] + keyIndex) >>> 0;
      index++;
      keyIndex++;
      if (index >= 624) {
        mt[0] = mt[623];
        index = 1;
      }
      if (keyIndex >= key.length) keyIndex = 0;
    }

    for (var j = 623; j > 0; j--) {
      var priorValue = mt[index - 1];
      var mixedValue = mt[index] ^ Math.imul(priorValue ^ (priorValue >>> 30), 1566083941);
      mt[index] = (mixedValue - index) >>> 0;
      index++;
      if (index >= 624) {
        mt[0] = mt[623];
        index = 1;
      }
    }
    mt[0] = 0x80000000;
    var mtIndex = 624;

    function nextUint32() {
      if (mtIndex >= 624) {
        for (var n = 0; n < 624; n++) {
          var y = (mt[n] & 0x80000000) | (mt[(n + 1) % 624] & 0x7fffffff);
          mt[n] = (mt[(n + 397) % 624] ^ (y >>> 1) ^
            ((y & 1) ? 0x9908b0df : 0)) >>> 0;
        }
        mtIndex = 0;
      }

      var value = mt[mtIndex++];
      value ^= value >>> 11;
      value ^= (value << 7) & 0x9d2c5680;
      value ^= (value << 15) & 0xefc60000;
      value ^= value >>> 18;
      return value >>> 0;
    }

    return function() {
      var high = nextUint32() >>> 5;
      var low = nextUint32() >>> 6;
      return (high * 67108864.0 + low) / 9007199254740992.0;
    };
  }

  function createStarField() {
    var random = createPythonRandom(STARFIELD_SEED);
    var stars = [];

    function randomizePosition(star) {
      var angle = random() * Math.PI * 2.0;
      var distanceRatio = Math.sqrt(random());
      var distance = distanceRatio * (FRAME_WIDTH / 2.0);
      star.x = Math.cos(angle) * distance;
      star.y = Math.sin(angle) * distance;
      star.size = (1.0 - distanceRatio) * 0.1 + 0.5;
    }

    for (var i = 0; i < STAR_COUNT; i++) {
      var star = {
        z: random() * MAX_STAR_DEPTH,
        x: 0,
        y: 0,
        size: 0.5
      };
      randomizePosition(star);
      stars.push(star);
    }

    return {
      stars: stars,
      update: function(speed) {
        for (var i = 0; i < stars.length; i++) {
          var star = stars[i];
          star.z -= speed * (2.0 - star.z / MAX_STAR_DEPTH);
          if (star.z <= 0.0) {
            star.z = MAX_STAR_DEPTH;
            randomizePosition(star);
          }
        }
      }
    };
  }

  function smoothstep(value) {
    value = Math.max(0.0, Math.min(1.0, value));
    return value * value * (3.0 - 2.0 * value);
  }

  function interpolate(start, end, progress) {
    return start + (end - start) * smoothstep(progress);
  }

  function starSpeedForFrame(frameNumber) {
    if (frameNumber <= STAR_ACCELERATION_FRAMES) {
      var accelerationProgress = frameNumber / STAR_ACCELERATION_FRAMES;
      return STAR_SPEED + (STAR_SPEED_PEAK - STAR_SPEED) * smoothstep(accelerationProgress);
    }

    var progress = (frameNumber - STAR_ACCELERATION_FRAMES) /
      (ANIMATED_FRAME_COUNT - 1 - STAR_ACCELERATION_FRAMES);
    progress = Math.max(0.0, Math.min(1.0, progress));
    if (progress >= 1.0) return STAR_HOLD_SPEED;

    var normalizedDecay = Math.log1p(STAR_DECEL_LOG_STRENGTH * progress) /
      Math.log1p(STAR_DECEL_LOG_STRENGTH);
    return STAR_SPEED_PEAK * (1.0 - normalizedDecay);
  }

  function settlingScale(progress) {
    var finalScale = 0.78;
    var oversizedScale = finalScale * 1.15;
    var bounceLowScale = finalScale * 0.93;
    var bounceHighScale = finalScale * 1.06;

    if (progress <= 0.42) {
      return interpolate(oversizedScale, bounceLowScale, progress / 0.42);
    }
    if (progress <= 0.72) {
      return interpolate(bounceLowScale, bounceHighScale, (progress - 0.42) / 0.30);
    }
    return interpolate(bounceHighScale, finalScale, (progress - 0.72) / 0.28);
  }

  function setOpacity(element, value) {
    if (element) element.setAttribute('opacity', value.toFixed(4));
  }

  function startHtmlLaunchSplash(onComplete) {
    if (window._directSmartHubLaunch) return false;

    var overlay = document.getElementById('html-launch-splash');
    var stage = document.getElementById('html-launch-splash-stage');
    var canvas = document.getElementById('html-launch-splash-stars');
    var svg = document.getElementById('html-launch-splash-logo');
    var context = canvas && canvas.getContext ? canvas.getContext('2d') : null;

    if (!overlay || !stage || !canvas || !context || !svg) {
      if (typeof onComplete === 'function') onComplete();
      return false;
    }

    var logoGroup = document.getElementById('html-splash-logo-group');
    var backgroundCircle = document.getElementById('html-splash-background-circle');
    var appName = document.getElementById('html-splash-app-name');
    var dolbyLogo = document.getElementById('html-splash-dolby-logo');
    var sectors = [];
    for (var sectorIndex = 0; sectorIndex < 8; sectorIndex++) {
      sectors.push(document.getElementById('html-splash-sector-' + sectorIndex));
    }

    window._normalLaunchSplashActive = true;
    window._normalLaunchSplashFinished = false;

    function resizeStage() {
      var viewportWidth = window.innerWidth || FRAME_WIDTH;
      var viewportHeight = window.innerHeight || FRAME_HEIGHT;
      var scale = Math.min(viewportWidth / FRAME_WIDTH, viewportHeight / FRAME_HEIGHT);
      stage.style.width = (FRAME_WIDTH * scale) + 'px';
      stage.style.height = (FRAME_HEIGHT * scale) + 'px';
    }

    resizeStage();
    window.addEventListener('resize', resizeStage);

    var starField = createStarField();
    context.lineCap = 'round';
    context.lineJoin = 'round';

    // Declare the renderer before initialization. initializeSplashWebGL()
    // assigns it; declaring it after the call would reset it to null and leave
    // the WebGL canvas visible but never draw into it.
    var splashWebGL = null;
    initializeSplashWebGL();

    var opacityBuckets = [];
    for (var bucketIndex = 0; bucketIndex < 16; bucketIndex++) {
      opacityBuckets.push({ alpha: bucketIndex / 15, stars: [] });
    }

    function initializeSplashWebGL() {
      if (!window.WebGL2RenderingContext) return false;
      var glCanvas = document.createElement('canvas');
      glCanvas.width = FRAME_WIDTH;
      glCanvas.height = FRAME_HEIGHT;
      glCanvas.setAttribute('aria-hidden', 'true');
      glCanvas.style.cssText = 'position:absolute;left:0;top:0;width:100%;height:100%;z-index:0;pointer-events:none;';
      var gl = null;
      var program = null;
      var starBuffer = null;
      var trailBuffer = null;
      var starVao = null;
      var trailVao = null;
      var starData = new Float32Array(STAR_COUNT * 4);
      var trailData = new Float32Array(STAR_COUNT * 6);
      var starCount = 0;
      var trailVertexCount = 0;

      var vertexSource = '#version 300 es\nin vec2 a_position; in float a_size; in float a_alpha; uniform vec2 u_resolution; out float v_alpha; out float v_radius; out float v_pointSize; void main(){ vec2 clip=(a_position/u_resolution)*2.0-1.0; gl_Position=vec4(clip.x,-clip.y,0.0,1.0); gl_PointSize=max(1.0,a_size); v_pointSize=gl_PointSize; v_radius=a_size*0.5; v_alpha=a_alpha; }';
      var fragmentSource = '#version 300 es\nprecision mediump float; in float v_alpha; in float v_radius; in float v_pointSize; out vec4 outColor; void main(){ vec2 p=(gl_PointCoord*2.0-1.0)*(v_pointSize*0.5); float d=length(p); float aa=max(fwidth(d),0.002); float coverage=v_radius<0.5 ? min(1.0,3.14159265*v_radius*v_radius) : 1.0-smoothstep(v_radius-aa,v_radius,d); float a=v_alpha*coverage; outColor=vec4(a,a,a,a); }';
      var trailVertexSource = '#version 300 es\nin vec2 a_position; in float a_alpha; uniform vec2 u_resolution; out float v_alpha; void main(){ vec2 clip=(a_position/u_resolution)*2.0-1.0; gl_Position=vec4(clip.x,-clip.y,0.0,1.0); v_alpha=a_alpha; }';
      var trailFragmentSource = '#version 300 es\nprecision mediump float; in float v_alpha; out vec4 outColor; void main(){ outColor=vec4(v_alpha,v_alpha,v_alpha,v_alpha); }';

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
      function link(vertexText, fragmentText) {
        var vertex = compile(gl.VERTEX_SHADER, vertexText);
        var fragment = compile(gl.FRAGMENT_SHADER, fragmentText);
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

      try {
        gl = glCanvas.getContext('webgl2', {
          alpha: true, antialias: true, premultipliedAlpha: true,
          preserveDrawingBuffer: false
        });
        if (!gl) return false;
        program = link(vertexSource, fragmentSource);
        var trailProgram = link(trailVertexSource, trailFragmentSource);
        if (!program || !trailProgram) {
          if (program) gl.deleteProgram(program);
          if (trailProgram) gl.deleteProgram(trailProgram);
          return false;
        }
        starBuffer = gl.createBuffer();
        trailBuffer = gl.createBuffer();
        if (!starBuffer || !trailBuffer) {
          if (starBuffer) gl.deleteBuffer(starBuffer);
          if (trailBuffer) gl.deleteBuffer(trailBuffer);
          if (starVao) gl.deleteVertexArray(starVao);
          if (trailVao) gl.deleteVertexArray(trailVao);
          gl.deleteProgram(program);
          gl.deleteProgram(trailProgram);
          var failedExtension = gl.getExtension('WEBGL_lose_context');
          if (failedExtension) failedExtension.loseContext();
          return false;
        }
        var starPosition = gl.getAttribLocation(program, 'a_position');
        var starSize = gl.getAttribLocation(program, 'a_size');
        var starAlpha = gl.getAttribLocation(program, 'a_alpha');
        var starResolution = gl.getUniformLocation(program, 'u_resolution');
        var trailPosition = gl.getAttribLocation(trailProgram, 'a_position');
        var trailAlpha = gl.getAttribLocation(trailProgram, 'a_alpha');
        var trailResolution = gl.getUniformLocation(trailProgram, 'u_resolution');
        if (starPosition < 0 || starSize < 0 || starAlpha < 0 ||
            trailPosition < 0 || trailAlpha < 0 ||
            !starResolution || !trailResolution) {
          gl.deleteBuffer(starBuffer);
          gl.deleteBuffer(trailBuffer);
          gl.deleteProgram(program);
          gl.deleteProgram(trailProgram);
          var failedExtension = gl.getExtension('WEBGL_lose_context');
          if (failedExtension) failedExtension.loseContext();
          return false;
        }
        starVao = gl.createVertexArray();
        trailVao = gl.createVertexArray();
        if (!starVao || !trailVao) {
          if (starVao) gl.deleteVertexArray(starVao);
          if (trailVao) gl.deleteVertexArray(trailVao);
          gl.deleteBuffer(starBuffer);
          gl.deleteBuffer(trailBuffer);
          gl.deleteProgram(program);
          gl.deleteProgram(trailProgram);
          var vaoFailedExtension = gl.getExtension('WEBGL_lose_context');
          if (vaoFailedExtension) vaoFailedExtension.loseContext();
          return false;
        }
        gl.bindBuffer(gl.ARRAY_BUFFER, starBuffer);
        gl.bufferData(gl.ARRAY_BUFFER, starData.byteLength, gl.DYNAMIC_DRAW);
        gl.bindVertexArray(starVao);
        gl.enableVertexAttribArray(starPosition);
        gl.vertexAttribPointer(starPosition, 2, gl.FLOAT, false, 16, 0);
        gl.enableVertexAttribArray(starSize);
        gl.vertexAttribPointer(starSize, 1, gl.FLOAT, false, 16, 8);
        gl.enableVertexAttribArray(starAlpha);
        gl.vertexAttribPointer(starAlpha, 1, gl.FLOAT, false, 16, 12);

        gl.bindBuffer(gl.ARRAY_BUFFER, trailBuffer);
        gl.bufferData(gl.ARRAY_BUFFER, trailData.byteLength, gl.DYNAMIC_DRAW);
        gl.bindVertexArray(trailVao);
        gl.enableVertexAttribArray(trailPosition);
        gl.vertexAttribPointer(trailPosition, 2, gl.FLOAT, false, 12, 0);
        gl.enableVertexAttribArray(trailAlpha);
        gl.vertexAttribPointer(trailAlpha, 1, gl.FLOAT, false, 12, 8);
        gl.bindVertexArray(null);
        gl.disable(gl.DEPTH_TEST);
        gl.enable(gl.BLEND);
        gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
        gl.clearColor(0, 0, 0, 0);
        glCanvas.addEventListener('webglcontextlost', function(event) {
          event.preventDefault();
          var renderer = splashWebGL;
          splashWebGL = null;
          if (renderer && renderer.canvas.parentNode) {
            renderer.canvas.width = 0;
            renderer.canvas.height = 0;
            renderer.canvas.parentNode.removeChild(renderer.canvas);
          }
          canvas.width = FRAME_WIDTH;
          canvas.height = FRAME_HEIGHT;
          context.lineCap = 'round';
          context.lineJoin = 'round';
          canvas.style.visibility = '';
        }, false);
        stage.appendChild(glCanvas);
        canvas.width = 0;
        canvas.height = 0;
        canvas.style.visibility = 'hidden';

        splashWebGL = {
          canvas: glCanvas,
          gl: gl,
          program: program,
          trailProgram: trailProgram,
          starBuffer: starBuffer,
          trailBuffer: trailBuffer,
          starVao: starVao,
          trailVao: trailVao,
          starData: starData,
          trailData: trailData,
          starPosition: starPosition,
          starSize: starSize,
          starAlpha: starAlpha,
          starResolution: starResolution,
          trailPosition: trailPosition,
          trailAlpha: trailAlpha,
          trailResolution: trailResolution,
          draw: function(speed) {
            starCount = 0;
            trailVertexCount = 0;
            var speedRatio = Math.min(1.0, Math.max(0.0, speed / STAR_SPEED_PEAK));
            var drawTrails = speed >= STAR_TRAIL_MIN_SPEED;
            var trailOpacity = drawTrails ? STAR_TRAIL_MAX_OPACITY * Math.pow(speedRatio, 1.25) : 0;
            for (var index = 0; index < starField.stars.length; index++) {
              var star = starField.stars[index];
              if (star.z <= 0.0) continue;
              var x = ((star.x / star.z) * FRAME_WIDTH) / 2.0 + LOGO_CENTER_X;
              var y = ((star.y / star.z) * FRAME_HEIGHT) / 2.0 + LOGO_CENTER_Y;
              var radius = (1.0 - star.z / MAX_STAR_DEPTH) * star.size * 3.0;
              if (radius <= 0.02 || x + radius < 0 || x - radius > FRAME_WIDTH ||
                  y + radius < 0 || y - radius > FRAME_HEIGHT) continue;
              var depthRatio = 1.0 - star.z / MAX_STAR_DEPTH;
              var opacity = STAR_MIN_OPACITY + (1.0 - STAR_MIN_OPACITY) *
                Math.pow(depthRatio, STAR_DEPTH_OPACITY_POWER);
              var alpha = Math.max(0, Math.min(15, Math.round(opacity * 15))) / 15;
              var starOffset = starCount * 4;
              starData[starOffset] = x;
              starData[starOffset + 1] = y;
              starData[starOffset + 2] = radius * 2.0;
              starData[starOffset + 3] = alpha;
              starCount++;

              if (drawTrails) {
                var dx = x - LOGO_CENTER_X;
                var dy = y - LOGO_CENTER_Y;
                var radialDistance = Math.sqrt(dx * dx + dy * dy);
                var trailLength = Math.min(
                  STAR_TRAIL_MAX_LENGTH,
                  radialDistance * STAR_TRAIL_RADIAL_FRACTION
                ) * speedRatio;
                if (radialDistance > 1.0 && trailLength >= 0.65) {
                  var tailX = x - (dx / radialDistance) * trailLength;
                  var tailY = y - (dy / radialDistance) * trailLength;
                  var trailAlpha = trailOpacity * alpha;
                  var trailOffset = trailVertexCount * 3;
                  trailData[trailOffset] = tailX;
                  trailData[trailOffset + 1] = tailY;
                  trailData[trailOffset + 2] = trailAlpha;
                  trailData[trailOffset + 3] = x;
                  trailData[trailOffset + 4] = y;
                  trailData[trailOffset + 5] = trailAlpha;
                  trailVertexCount += 2;
                }
              }
            }

            gl.viewport(0, 0, FRAME_WIDTH, FRAME_HEIGHT);
            gl.clear(gl.COLOR_BUFFER_BIT);
            if (trailVertexCount) {
              gl.useProgram(trailProgram);
              gl.bindVertexArray(trailVao);
              gl.uniform2f(trailResolution, FRAME_WIDTH, FRAME_HEIGHT);
              gl.bindBuffer(gl.ARRAY_BUFFER, trailBuffer);
              gl.bufferSubData(gl.ARRAY_BUFFER, 0, trailData, 0, trailVertexCount * 3);
              gl.drawArrays(gl.LINES, 0, trailVertexCount);
            }
            if (starCount) {
              gl.useProgram(program);
              gl.bindVertexArray(starVao);
              gl.uniform2f(starResolution, FRAME_WIDTH, FRAME_HEIGHT);
              gl.bindBuffer(gl.ARRAY_BUFFER, starBuffer);
              gl.bufferSubData(gl.ARRAY_BUFFER, 0, starData, 0, starCount * 4);
              gl.drawArrays(gl.POINTS, 0, starCount);
            }
          }
        };
        return true;
      } catch (error) {
        if (gl) {
          if (starVao) gl.deleteVertexArray(starVao);
          if (trailVao) gl.deleteVertexArray(trailVao);
          if (starBuffer) gl.deleteBuffer(starBuffer);
          if (trailBuffer) gl.deleteBuffer(trailBuffer);
          if (program) gl.deleteProgram(program);
          if (trailProgram) gl.deleteProgram(trailProgram);
          var failedExtension = gl.getExtension('WEBGL_lose_context');
          if (failedExtension) failedExtension.loseContext();
        }
        if (glCanvas.parentNode) glCanvas.parentNode.removeChild(glCanvas);
        return false;
      }
    }

    function releaseSplashWebGL() {
      var renderer = splashWebGL;
      if (!renderer) return;
      splashWebGL = null;
      var gl = renderer.gl;
      if (gl) {
        gl.deleteBuffer(renderer.starBuffer);
        gl.deleteBuffer(renderer.trailBuffer);
        gl.deleteVertexArray(renderer.starVao);
        gl.deleteVertexArray(renderer.trailVao);
        gl.deleteProgram(renderer.program);
        gl.deleteProgram(renderer.trailProgram);
        var extension = gl.getExtension('WEBGL_lose_context');
        if (extension) extension.loseContext();
      }
      renderer.canvas.width = 0;
      renderer.canvas.height = 0;
      if (renderer.canvas.parentNode) renderer.canvas.parentNode.removeChild(renderer.canvas);
      canvas.style.visibility = '';
    }

    function drawStarFieldCanvas(speed) {
      context.clearRect(0, 0, FRAME_WIDTH, FRAME_HEIGHT);
      var speedRatio = Math.min(1.0, Math.max(0.0, speed / STAR_SPEED_PEAK));
      var drawTrails = speed >= STAR_TRAIL_MIN_SPEED;
      var trailOpacity = drawTrails ? STAR_TRAIL_MAX_OPACITY * Math.pow(speedRatio, 1.25) : 0;
      var strokeWidth = 0.60 + 0.35 * speedRatio;
      for (var resetBucketIndex = 0; resetBucketIndex < opacityBuckets.length; resetBucketIndex++) {
        opacityBuckets[resetBucketIndex].stars.length = 0;
      }

      for (var i = 0; i < starField.stars.length; i++) {
        var star = starField.stars[i];
        if (star.z <= 0.0) continue;

        var x = ((star.x / star.z) * FRAME_WIDTH) / 2.0 + LOGO_CENTER_X;
        var y = ((star.y / star.z) * FRAME_HEIGHT) / 2.0 + LOGO_CENTER_Y;
        var radius = (1.0 - star.z / MAX_STAR_DEPTH) * star.size * 3.0;

        if (radius <= 0.02 || x + radius < 0 || x - radius > FRAME_WIDTH ||
            y + radius < 0 || y - radius > FRAME_HEIGHT) {
          continue;
        }

        var depthRatio = 1.0 - star.z / MAX_STAR_DEPTH;
        var starOpacity = STAR_MIN_OPACITY + (1.0 - STAR_MIN_OPACITY) *
          Math.pow(depthRatio, STAR_DEPTH_OPACITY_POWER);
        var opacityBucket = Math.max(0, Math.min(15, Math.round(starOpacity * 15)));
        var bucketStars = opacityBuckets[opacityBucket].stars;
        bucketStars.push(x, y, radius);
      }

      // Preserve depth-based opacity while batching thousands of individual
      // draw calls into at most 16 strokes and 16 fills on the TV's Canvas 2D.
      if (drawTrails) {
        for (var trailBucketIndex = 0; trailBucketIndex < opacityBuckets.length; trailBucketIndex++) {
          var trailBucket = opacityBuckets[trailBucketIndex];
          if (!trailBucket.stars.length) continue;

          context.beginPath();
          for (var trailIndex = 0; trailIndex < trailBucket.stars.length; trailIndex += 3) {
            var trailX = trailBucket.stars[trailIndex];
            var trailY = trailBucket.stars[trailIndex + 1];
            var dx = trailX - LOGO_CENTER_X;
            var dy = trailY - LOGO_CENTER_Y;
            var radialDistance = Math.sqrt(dx * dx + dy * dy);
            var trailLength = Math.min(
              STAR_TRAIL_MAX_LENGTH,
              radialDistance * STAR_TRAIL_RADIAL_FRACTION
            ) * speedRatio;

            if (radialDistance > 1.0 && trailLength >= 0.65) {
              var tailX = trailX - (dx / radialDistance) * trailLength;
              var tailY = trailY - (dy / radialDistance) * trailLength;
              context.moveTo(tailX, tailY);
              context.lineTo(trailX, trailY);
            }
          }
          context.globalAlpha = trailOpacity * trailBucket.alpha;
          context.strokeStyle = '#ffffff';
          context.lineWidth = strokeWidth;
          context.stroke();
        }
      }

      for (var pointBucketIndex = 0; pointBucketIndex < opacityBuckets.length; pointBucketIndex++) {
        var pointBucket = opacityBuckets[pointBucketIndex];
        if (!pointBucket.stars.length) continue;

        context.beginPath();
        for (var pointIndex = 0; pointIndex < pointBucket.stars.length; pointIndex += 3) {
          var pointX = pointBucket.stars[pointIndex];
          var pointY = pointBucket.stars[pointIndex + 1];
          var pointRadius = pointBucket.stars[pointIndex + 2];
          context.moveTo(pointX + pointRadius, pointY);
          context.arc(pointX, pointY, pointRadius, 0, Math.PI * 2, false);
        }
        context.globalAlpha = pointBucket.alpha;
        context.fillStyle = '#ffffff';
        context.fill();
      }
      context.globalAlpha = 1.0;
    }

    function drawStarField(speed) {
      if (splashWebGL) splashWebGL.draw(speed);
      else drawStarFieldCanvas(speed);
    }

    function drawLogoFrame(frameNumber) {
      var scale;
      var fade;

      if (frameNumber < SECTOR_PHASE_FRAMES) {
        scale = 0.78 * 1.15;
        fade = 0.0;
      } else {
        var settleFrame = frameNumber - SECTOR_PHASE_FRAMES;
        var progress = Math.min(1.0, (settleFrame + 1) / SETTLE_FRAMES);
        scale = settlingScale(progress);
        fade = progress;
      }

      logoGroup.setAttribute(
        'transform',
        'translate(' + LOGO_CENTER_X + ' ' + LOGO_CENTER_Y + ') scale(' +
          scale.toFixed(5) + ') translate(-128 -128)'
      );
      backgroundCircle.setAttribute('fill-opacity', fade.toFixed(4));
      setOpacity(appName, fade);

      var dolbyOpacity = 0.0;
      if (frameNumber >= DOLBY_LOGO_FADE_START_FRAME) {
        var dolbyProgress = Math.min(
          1.0,
          (frameNumber - DOLBY_LOGO_FADE_START_FRAME + 1) / DOLBY_LOGO_FADE_IN_FRAMES
        );
        dolbyOpacity = smoothstep(dolbyProgress);
      }
      setOpacity(dolbyLogo, dolbyOpacity);

      for (var i = 0; i < sectors.length; i++) {
        var startFrame = i * SECTOR_INTERVAL_FRAMES;
        var opacity = frameNumber < startFrame ? 0.0 :
          Math.min(1.0, (frameNumber - startFrame + 1) / SECTOR_FADE_FRAMES);
        setOpacity(sectors[i], opacity);
      }
    }

    var lastRenderedFrame = -1;
    var splashPerformance = {
      renderedFrames: 0,
      firstFrameAt: 0,
      lastFrameAt: 0,
      previousFrameAt: 0,
      totalFrameIntervalMs: 0,
      maxFrameIntervalMs: 0,
      framesOver16_67Ms: 0,
      framesOver25Ms: 0,
      framesOver33_33Ms: 0,
      updateTotalMs: 0,
      updateMaxMs: 0,
      updateSamples: 0,
      drawTotalMs: 0,
      drawMaxMs: 0,
      logoTotalMs: 0,
      logoMaxMs: 0,
      webgl2Frames: 0,
      canvas2dFrames: 0
    };

    function recordSplashPhase(totalKey, maxKey, duration) {
      splashPerformance[totalKey] += duration;
      if (duration > splashPerformance[maxKey]) {
        splashPerformance[maxKey] = duration;
      }
    }

    function logSplashPerformance() {
      var metrics = splashPerformance;
      var measuredDurationMs = metrics.firstFrameAt && metrics.lastFrameAt > metrics.firstFrameAt
        ? metrics.lastFrameAt - metrics.firstFrameAt : 0;
      var intervalCount = Math.max(0, metrics.renderedFrames - 1);
      var effectiveFps = measuredDurationMs > 0
        ? intervalCount * 1000 / measuredDurationMs : 0;
      var averageIntervalMs = intervalCount > 0
        ? metrics.totalFrameIntervalMs / intervalCount : 0;
      var averageUpdateMs = metrics.updateSamples > 0
        ? metrics.updateTotalMs / metrics.updateSamples : 0;
      var renderer = metrics.webgl2Frames && metrics.canvas2dFrames
        ? 'webgl2+canvas2d'
        : metrics.webgl2Frames ? 'webgl2' : 'canvas2d';

      console.log(
        '[launch_splash.js] Performance:' +
        ' renderer=' + renderer +
        ' effectiveFps=' + effectiveFps.toFixed(2) +
        ' renderedFrames=' + metrics.renderedFrames +
        ' measuredDurationMs=' + measuredDurationMs.toFixed(2) +
        ' avgFrameIntervalMs=' + averageIntervalMs.toFixed(2) +
        ' maxFrameIntervalMs=' + metrics.maxFrameIntervalMs.toFixed(2) +
        ' framesOver16_67ms=' + metrics.framesOver16_67Ms +
        ' framesOver25ms=' + metrics.framesOver25Ms +
        ' framesOver33_33ms=' + metrics.framesOver33_33Ms +
        ' avgUpdateMs=' + averageUpdateMs.toFixed(3) +
        ' maxUpdateMs=' + metrics.updateMaxMs.toFixed(3) +
        ' avgDrawMs=' + (metrics.renderedFrames
          ? metrics.drawTotalMs / metrics.renderedFrames : 0).toFixed(3) +
        ' maxDrawMs=' + metrics.drawMaxMs.toFixed(3) +
        ' avgLogoMs=' + (metrics.renderedFrames
          ? metrics.logoTotalMs / metrics.renderedFrames : 0).toFixed(3) +
        ' maxLogoMs=' + metrics.logoMaxMs.toFixed(3) +
        ' webgl2Frames=' + metrics.webgl2Frames +
        ' canvas2dFrames=' + metrics.canvas2dFrames
      );
    }

    function renderThroughFrame(targetFrame) {
      targetFrame = Math.min(TOTAL_FRAMES - 1, targetFrame);
      var frameStartedAt = nowMilliseconds();

      if (splashPerformance.previousFrameAt > 0) {
        var frameInterval = frameStartedAt - splashPerformance.previousFrameAt;
        splashPerformance.totalFrameIntervalMs += frameInterval;
        if (frameInterval > splashPerformance.maxFrameIntervalMs) {
          splashPerformance.maxFrameIntervalMs = frameInterval;
        }
        if (frameInterval > 16.67) splashPerformance.framesOver16_67Ms++;
        if (frameInterval > 25) splashPerformance.framesOver25Ms++;
        if (frameInterval > 33.33) splashPerformance.framesOver33_33Ms++;
      } else {
        splashPerformance.firstFrameAt = frameStartedAt;
      }
      splashPerformance.previousFrameAt = frameStartedAt;
      splashPerformance.lastFrameAt = frameStartedAt;
      splashPerformance.renderedFrames++;

      // Advance the simulation once per displayed frame. Catch-up loops after a
      // delayed frame create bursts of thousands of updates and visible stutter.
      if (targetFrame > lastRenderedFrame) {
        // Speeds are expressed per 60 Hz frame. Scale by elapsed frame steps
        // so dropped frames do not slow the starfield or require catch-up loops.
        var elapsedFrames = lastRenderedFrame < 0 ? 1 : targetFrame - lastRenderedFrame;
        var updateStartedAt = nowMilliseconds();
        starField.update(starSpeedForFrame(targetFrame) * elapsedFrames);
        var updateDuration = nowMilliseconds() - updateStartedAt;
        splashPerformance.updateSamples++;
        recordSplashPhase('updateTotalMs', 'updateMaxMs', updateDuration);
      }
      lastRenderedFrame = targetFrame;

      var currentSpeed = targetFrame < ANIMATED_FRAME_COUNT
        ? starSpeedForFrame(targetFrame) : 0.0;
      var drawStartedAt = nowMilliseconds();
      drawStarField(currentSpeed);
      recordSplashPhase('drawTotalMs', 'drawMaxMs', nowMilliseconds() - drawStartedAt);
      if (splashWebGL) splashPerformance.webgl2Frames++;
      else splashPerformance.canvas2dFrames++;

      var logoStartedAt = nowMilliseconds();
      drawLogoFrame(targetFrame);
      recordSplashPhase('logoTotalMs', 'logoMaxMs', nowMilliseconds() - logoStartedAt);
    }

    var audioPlayback = null;
    var durationMs = TOTAL_FRAMES * 1000 / FPS;
    var requestFrame = typeof window.requestAnimationFrame === 'function'
      ? function(callback) { window.requestAnimationFrame(callback); }
      : function(callback) {
        window.setTimeout(function() {
          callback(window.performance && typeof window.performance.now === 'function'
            ? window.performance.now() : Date.now());
        }, 1000 / FPS);
      };
    var animationStarted = false;
    var animationStartAudioTime = 0;
    var audioContext = null;
    var silentFallbackStartTime = 0;
    var usingAudioClock = false;

    function nowMilliseconds() {
      return window.performance && typeof window.performance.now === 'function'
        ? window.performance.now() : Date.now();
    }

    var startupHandoffStarted = false;
    var splashFadeStarted = false;
    var splashFadeCompleted = false;

    function finishSplash() {
      if (startupHandoffStarted) return;
      startupHandoffStarted = true;
      if (audioPlayback && audioPlayback.source) {
        try { audioPlayback.source.stop(); } catch (error) {}
      }

      // Emit one compact summary; never log synchronously on every animation frame.
      logSplashPerformance();

      // Start normal initialization while the final starfield remains visible.
      // Keep the splash opaque until the real UI layer has begun appearing below it.
      window._normalLaunchSplashFinished = true;
      if (typeof onComplete === 'function') onComplete();
      waitForUiReveal();
    }

    var splashFadeFallbackTimer = 0;

    function completeSplashFade() {
      if (splashFadeCompleted) return;
      splashFadeCompleted = true;
      if (splashFadeFallbackTimer) {
        window.clearTimeout(splashFadeFallbackTimer);
        splashFadeFallbackTimer = 0;
      }
      overlay.removeEventListener('transitionend', handleSplashFadeTransitionEnd, false);
      overlay.classList.remove('is-active');
      overlay.style.opacity = '';
      overlay.style.transition = '';
      window.removeEventListener('resize', resizeStage);

      // Release WebGL only after the overlay has completed its opacity fade.
      releaseSplashWebGL();
      window._normalLaunchSplashActive = false;
    }

    function handleSplashFadeTransitionEnd(event) {
      if (event.target !== overlay || event.propertyName !== 'opacity') return;
      completeSplashFade();
    }

    function beginSplashFade() {
      if (splashFadeStarted) return;
      splashFadeStarted = true;

      // Let the UI's own opacity transition begin before fading the splash away.
      requestFrame(function() {
        requestFrame(function() {
          overlay.addEventListener('transitionend', handleSplashFadeTransitionEnd, false);
          overlay.style.transition = 'opacity 500ms ease-in-out';
          overlay.style.opacity = '0';

          // Safety net for engines that fail to dispatch transitionend (for
          // example, if the transition is interrupted or reduced to zero).
          // This is longer than the declared 500ms transition, never shorter.
          splashFadeFallbackTimer = window.setTimeout(completeSplashFade, 650);
        });
      });
    }

    function waitForUiReveal() {
      var mainUi = document.getElementById('main-ui-layer');

      var lastHandoffFrameAt = 0;
      function waitFrame() {
        if (splashFadeCompleted) return;

        // Continue the low-speed starfield while startup runs and throughout
        // the crossfade, scaling movement to elapsed time at the 60 Hz baseline.
        var handoffFrameAt = nowMilliseconds();
        var elapsedFrames = lastHandoffFrameAt > 0
          ? Math.max(0, (handoffFrameAt - lastHandoffFrameAt) * FPS / 1000)
          : 1;
        lastHandoffFrameAt = handoffFrameAt;
        starField.update(STAR_HOLD_SPEED * elapsedFrames);
        drawStarField(STAR_HOLD_SPEED);

        if (mainUi && !mainUi.classList.contains('ui-inactive') &&
            getComputedStyle(mainUi).display !== 'none') {
          beginSplashFade();
        }
        requestFrame(waitFrame);
      }

      requestFrame(waitFrame);
    }

    function animationFrame() {
      if (!animationStarted) return;

      var elapsed = usingAudioClock && audioContext
        ? Math.max(0, (audioContext.currentTime - animationStartAudioTime) * 1000)
        : Math.max(0, nowMilliseconds() - silentFallbackStartTime);

      if (elapsed >= durationMs) {
        renderThroughFrame(TOTAL_FRAMES - 1);
        finishSplash();
        return;
      }

      var targetFrame = Math.floor(elapsed * FPS / 1000);
      if (targetFrame > lastRenderedFrame) renderThroughFrame(targetFrame);
      requestFrame(animationFrame);
    }

    function beginAnimation(playback) {
      if (animationStarted) return;
      animationStarted = true;
      audioPlayback = playback || null;
      usingAudioClock = !!(playback && playback.context);
      audioContext = usingAudioClock ? playback.context : null;
      if (usingAudioClock) {
        animationStartAudioTime = playback.startTime;
        // The shortened visual presentation owns the hand-off time; the shared
        // splash sound is stopped when this duration completes.
      } else {
        silentFallbackStartTime = nowMilliseconds();
      }
      renderThroughFrame(0);
      requestFrame(animationFrame);
    }

    function showPreparedStarfield() {
      // The audio context and decoded sound are prepared before exposing this frame.
      drawStarField(0);
      drawLogoFrame(-1);
      overlay.classList.add('is-active');
    }

    function startPreparedPresentation() {
      var playback = null;
      try {
        if (typeof window.playLaunchSplashSound === 'function') {
          playback = window.playLaunchSplashSound();
        }
      } catch (error) {
        console.warn('[launch_splash.js] Could not start the launch sound in the shared audio context:', error);
      }

      showPreparedStarfield();
      beginAnimation(playback);
    }

    function startSilentFallback(error) {
      console.warn('[launch_splash.js] Shared launch audio could not be prepared:', error);
      startPreparedPresentation();
    }

    // Reuse the navigation UI's AudioContext. Fetching and decoding happen while
    // the screen remains black; neither the splash nor normal UI startup is exposed
    // until the shared audio engine reports that it is ready.
    if (typeof window.prepareLaunchSplashAudio === 'function') {
      Promise.resolve().then(function() {
        return window.prepareLaunchSplashAudio();
      }).then(function() {
        startPreparedPresentation();
      }).catch(startSilentFallback);
    } else {
      startSilentFallback(new Error('Shared navigation audio engine is unavailable.'));
    }
    return true;
  }

  window.startHtmlLaunchSplash = startHtmlLaunchSplash;
  window._normalLaunchSplashActive = false;
  window._normalLaunchSplashFinished = false;
})();