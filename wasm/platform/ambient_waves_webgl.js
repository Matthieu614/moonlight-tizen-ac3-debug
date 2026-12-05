(function(global) {
  'use strict';

  function createInstance() {
  // WebGL 2.0 renderer for Waves. Fallback SVG is emitted only on startup
  // configurations where WebGL 2.0 is unavailable.
  var WAVE_DATA = [[[[0,105,93.8,125.9,191.6,157.8,296,138],[296,138,400.4,118.2,522.2,73.8,630,114],[630,114,737.8,154.2,850.6,99.5,952,98],[952,98,1053.4,96.5,1150.5,123.3,1270,94],[1270,94,1329.7,79.3,1384.9,92.2,1440,105]],[[0,105,84,90.5,215.9,85.7,340,74],[340,74,464.1,62.3,499.3,91.3,616,116],[616,116,732.7,140.7,860.6,91.1,965,68],[965,68,1069.4,44.9,1161.2,137.5,1254,155],[1254,155,1300.4,163.7,1370.2,134.4,1440,105]],[[0,105,75,125.4,201.8,160.5,313,131],[313,131,424.2,101.5,497.5,108.8,629,119],[629,119,760.5,129.2,873.5,79,966,59],[966,59,1058.5,39,1185.7,125.8,1293,155],[1293,155,1346.6,169.6,1393.3,137.3,1440,105]],[[0,105,116.5,82.3,204.8,157.8,300,147],[300,147,395.2,136.2,551,151.7,649,147],[649,147,747,142.3,869.8,8.2,974,53],[974,53,1078.2,97.8,1146.5,123.9,1271,106],[1271,106,1333.2,97,1386.6,101,1440,105]]],[[[0,245,115.4,253.3,182.2,184.8,290,207],[290,207,397.8,229.2,536.7,310.1,621,269],[621,269,705.3,227.9,862,288.4,981,275],[981,275,1100,261.6,1138.8,212,1250,240],[1250,240,1305.6,254,1372.8,249.5,1440,245]],[[0,245,115.2,205.7,218.6,206.8,303,254],[303,254,387.4,301.2,548.8,218.7,665,195],[665,195,781.2,171.3,826.3,251.7,941,252],[941,252,1055.7,252.3,1182.9,231.1,1290,227],[1290,227,1343.6,224.9,1391.8,235,1440,245]],[[0,245,75.5,238.9,210.4,169.9,317,203],[317,203,423.6,236.1,530.5,261.1,652,248],[652,248,773.5,234.9,891.9,255,988,231],[988,231,1084.1,207,1133,269.9,1251,277],[1251,277,1310,280.5,1375,262.8,1440,245]],[[0,245,141.6,213.8,204.5,248.7,308,260],[308,260,411.5,271.3,542.2,263.2,647,277],[647,277,751.8,290.8,842.8,310.6,946,284],[946,284,1049.2,257.4,1176.2,225.8,1274,243],[1274,243,1322.9,251.6,1381.4,248.3,1440,245]]],[[[0,385,109.3,441.2,180,378.5,295,358],[295,358,410,337.5,535.4,399.1,644,386],[644,386,752.6,372.9,866,344.9,951,334],[951,334,1036,323.1,1137.2,323.6,1254,340],[1254,340,1312.4,348.2,1376.2,366.6,1440,385]],[[0,385,106,370.7,192.7,344,297,350],[297,350,401.3,356,509.7,336.5,632,335],[632,335,754.3,333.5,880.7,375.9,977,359],[977,359,1073.3,342.1,1199,390.5,1303,410],[1303,410,1355,419.7,1397.5,402.4,1440,385]],[[0,385,113.9,361.7,231.5,330.9,347,338],[347,338,462.5,345.1,531.4,379.5,613,404],[613,404,694.6,428.5,861.2,383,966,349],[966,349,1070.8,315,1131.9,343,1253,357],[1253,357,1313.6,364,1376.8,374.5,1440,385]],[[0,385,76.6,367.8,195.8,364.7,316,350],[316,350,436.2,335.3,502.6,376.7,619,366],[619,366,735.4,355.3,856.6,394.2,954,425],[954,425,1051.4,455.8,1173.4,419.7,1281,423],[1281,423,1334.8,424.6,1387.4,404.8,1440,385]]],[[[0,525,79.3,509.1,208.8,528.1,332,521],[332,521,455.2,513.9,511.6,509.7,635,512],[635,512,758.4,514.3,840.9,546.7,939,536],[939,536,1037.1,525.3,1166.3,540.5,1262,564],[1262,564,1309.8,575.7,1374.9,550.4,1440,525]],[[0,525,83.8,522.4,181.1,537.4,312,531],[312,531,442.9,524.6,540.8,540.3,646,524],[646,524,751.2,507.7,861.5,527.6,964,572],[964,572,1066.5,616.4,1187.6,507.4,1287,487],[1287,487,1336.7,476.8,1388.4,500.9,1440,525]],[[0,525,137.4,474.3,210.3,528,316,533],[316,533,421.7,538,568.3,461.8,657,484],[657,484,745.7,506.2,837.2,489.4,939,511],[939,511,1040.8,532.6,1158.9,583.4,1274,560],[1274,560,1331.5,548.3,1385.8,536.6,1440,525]],[[0,525,79,575.7,198.2,524.1,313,499],[313,499,427.8,473.9,536.4,567.4,663,557],[663,557,789.6,546.6,844,550.1,940,536],[940,536,1036,521.9,1174.9,482.7,1278,507],[1278,507,1329.5,519.1,1384.8,522.1,1440,525]]]];
  var WAVE_OPACITIES = [0.265, 0.4, 0.53, 1.0];
  var KEYFRAME_MS = 1000, CURVE_STEPS = 32, CURVE_SEGMENTS = 5;
  var VERTEX_COUNT = CURVE_SEGMENTS * CURVE_STEPS * 2 + 2;
  var FLOATS_PER_WAVE = VERTEX_COUNT * 2;
  var canvas = null, gl = null, program = null, vertexBuffer = null, vertexArray = null, vertexData = null;
  var animationFrame = 0, startedAt = 0, pausedAt = null, paused = false, wrapper = null, lost = false;
  var positionLocation = -1, colorLocation = null, waveColor = null;
  var renderOpacity = 1;
  var VERTEX_SHADER = '#version 300 es\nin vec2 a_position; void main(void) { gl_Position = vec4(a_position, 0.0, 1.0); }';
  var FRAGMENT_SHADER = '#version 300 es\nprecision mediump float; uniform vec4 u_color; out vec4 outColor; void main(void) { outColor = vec4(u_color.rgb * u_color.a, u_color.a); }';

  function compileShader(context, type, source) {
    var shader = context.createShader(type);
    if (!shader) return null;
    context.shaderSource(shader, source);
    context.compileShader(shader);
    if (!context.getShaderParameter(shader, context.COMPILE_STATUS)) {
      context.deleteShader(shader);
      return null;
    }
    return shader;
  }
  function parseColor(value) {
    var match = /^#([0-9a-f]{3}|[0-9a-f]{6})$/i.exec(value.trim());
    if (match) {
      var hex = match[1];
      if (hex.length === 3) return [
        parseInt(hex.charAt(0) + hex.charAt(0), 16) / 255,
        parseInt(hex.charAt(1) + hex.charAt(1), 16) / 255,
        parseInt(hex.charAt(2) + hex.charAt(2), 16) / 255
      ];
      return [parseInt(hex.slice(0, 2), 16) / 255, parseInt(hex.slice(2, 4), 16) / 255, parseInt(hex.slice(4, 6), 16) / 255];
    }
    match = /^rgba?\(\s*([\d.]+)[, ]+([\d.]+)[, ]+([\d.]+)/i.exec(value);
    if (match) return [
      Math.max(0, Math.min(255, Number(match[1]))) / 255,
      Math.max(0, Math.min(255, Number(match[2]))) / 255,
      Math.max(0, Math.min(255, Number(match[3]))) / 255
    ];
    return null;
  }
  function getWaveColor() {
    var body = document.body;
    var accent = body ? global.getComputedStyle(body).getPropertyValue('--theme-accent') : '';
    return parseColor(accent) || [0.533, 0.965, 0.984];
  }
  function createProgram(context) {
    var vertex = compileShader(context, context.VERTEX_SHADER, VERTEX_SHADER);
    var fragment = compileShader(context, context.FRAGMENT_SHADER, FRAGMENT_SHADER);
    if (!vertex || !fragment) {
      if (vertex) context.deleteShader(vertex);
      if (fragment) context.deleteShader(fragment);
      return null;
    }
    var result = context.createProgram();
    if (!result) {
      context.deleteShader(vertex); context.deleteShader(fragment); return null;
    }
    context.attachShader(result, vertex); context.attachShader(result, fragment);
    context.linkProgram(result);
    context.deleteShader(vertex); context.deleteShader(fragment);
    if (!context.getProgramParameter(result, context.LINK_STATUS)) {
      context.deleteProgram(result); return null;
    }
    return result;
  }
  function cubic(a, b, c, d, t) {
    var inverse = 1 - t;
    return inverse * inverse * inverse * a + 3 * inverse * inverse * t * b +
      3 * inverse * t * t * c + t * t * t * d;
  }
  function interpolate(a, b, amount) { return a + (b - a) * amount; }
  function buildWaveVertices(waveIndex, elapsed, target, offset) {
    var phase = (elapsed % (KEYFRAME_MS * 4)) / KEYFRAME_MS;
    var frameIndex = Math.floor(phase), frameAmount = phase - frameIndex;
    var from = WAVE_DATA[waveIndex][frameIndex], to = WAVE_DATA[waveIndex][(frameIndex + 1) % 4];
    var cursor = offset;
    for (var segment = 0; segment < CURVE_SEGMENTS; segment++) {
      var a = from[segment], b = to[segment];
      for (var step = segment === 0 ? 0 : 1; step <= CURVE_STEPS; step++) {
        var t = step / CURVE_STEPS;
        var x0 = interpolate(a[0], b[0], frameAmount), y0 = interpolate(a[1], b[1], frameAmount);
        var x1 = interpolate(a[2], b[2], frameAmount), y1 = interpolate(a[3], b[3], frameAmount);
        var x2 = interpolate(a[4], b[4], frameAmount), y2 = interpolate(a[5], b[5], frameAmount);
        var x3 = interpolate(a[6], b[6], frameAmount), y3 = interpolate(a[7], b[7], frameAmount);
        var x = cubic(x0, x1, x2, x3, t), y = cubic(y0, y1, y2, y3, t);
        target[cursor++] = (x / 1440) * 2 - 1;
        target[cursor++] = 1 - (y / 690) * 2;
        target[cursor++] = (x / 1440) * 2 - 1;
        target[cursor++] = 1 - (700 / 690) * 2;
      }
    }
    return cursor - offset;
  }
  function render(timestamp) {
    if (!gl || lost || paused || !canvas || !wrapper || document.hidden) return;
    var width = Math.max(1, wrapper.clientWidth), height = Math.max(1, wrapper.clientHeight);
    var ratio = Math.min(2, Math.max(1, global.devicePixelRatio || 1));
    var pixelWidth = Math.max(1, Math.round(width * ratio)), pixelHeight = Math.max(1, Math.round(height * ratio));
    if (canvas.width !== pixelWidth || canvas.height !== pixelHeight) {
      canvas.width = pixelWidth; canvas.height = pixelHeight;
      gl.viewport(0, 0, pixelWidth, pixelHeight);
    }
    var elapsed = Math.max(0, timestamp - startedAt);
    for (var i = 0; i < 4; i++) buildWaveVertices(i, elapsed, vertexData, i * FLOATS_PER_WAVE);
    gl.clear(gl.COLOR_BUFFER_BIT);
    gl.useProgram(program);
    gl.bindBuffer(gl.ARRAY_BUFFER, vertexBuffer);
    gl.bufferSubData(gl.ARRAY_BUFFER, 0, vertexData);
    gl.bindVertexArray(vertexArray);
    for (var wave = 0; wave < 4; wave++) {
      gl.uniform4f(colorLocation, waveColor[0], waveColor[1], waveColor[2], WAVE_OPACITIES[wave] * renderOpacity);
      gl.drawArrays(gl.TRIANGLE_STRIP, wave * VERTEX_COUNT, VERTEX_COUNT);
    }
    animationFrame = global.requestAnimationFrame(render);
  }
  function releaseResources(loseContext) {
    if (animationFrame) { global.cancelAnimationFrame(animationFrame); animationFrame = 0; }
    paused = false;
    pausedAt = null;
    if (canvas) canvas.removeEventListener('webglcontextlost', handleContextLost, false);
    if (gl && !lost) {
      if (vertexArray) gl.deleteVertexArray(vertexArray);
      if (vertexBuffer) gl.deleteBuffer(vertexBuffer);
      if (program) gl.deleteProgram(program);
      if (loseContext) {
        var extension = gl.getExtension('WEBGL_lose_context');
        if (extension) extension.loseContext();
      }
    }
    vertexArray = null; vertexBuffer = null; program = null; vertexData = null; waveColor = null; gl = null;
    if (canvas) {
      canvas.width = 0; canvas.height = 0;
      if (canvas.parentNode) canvas.parentNode.removeChild(canvas);
      canvas = null;
    }
    if (wrapper) wrapper.classList.remove('ambient-wave-webgl-active');
    wrapper = null;
    renderOpacity = 1;
  }
  function handleContextLost(event) {
    lost = true;
    releaseResources(false);
  }
  function start(targetElement) {
    if (canvas || !global.WebGL2RenderingContext || document.hidden) return !!canvas;
    wrapper = targetElement || document.getElementById('ambient-trails');
    // Apply the original Waves intensity in the shader, never through CSS
    // opacity on the WebGL canvas or its wrapper.
    renderOpacity = 0.35;
    if (!wrapper) {
      renderOpacity = 1;
      return false;
    }
    canvas = document.createElement('canvas');
    canvas.className = 'ambient-wave-webgl';
    canvas.setAttribute('aria-hidden', 'true');
    canvas.addEventListener('webglcontextlost', handleContextLost, false);
    canvas.style.cssText = 'position:absolute;left:0;top:0;width:100%;height:100%;pointer-events:none;';
    lost = false;
    try {
      gl = canvas.getContext('webgl2', { alpha:true, antialias:true, premultipliedAlpha:true, preserveDrawingBuffer:false });
      if (!gl) { releaseResources(false); return false; }
      program = createProgram(gl);
      if (!program) { releaseResources(true); return false; }
      vertexBuffer = gl.createBuffer();
      if (!vertexBuffer) { releaseResources(true); return false; }
      vertexData = new Float32Array(FLOATS_PER_WAVE * 4);
      waveColor = getWaveColor();
      gl.bindBuffer(gl.ARRAY_BUFFER, vertexBuffer);
      gl.bufferData(gl.ARRAY_BUFFER, vertexData.byteLength, gl.DYNAMIC_DRAW);
      positionLocation = gl.getAttribLocation(program, 'a_position');
      colorLocation = gl.getUniformLocation(program, 'u_color');
      if (positionLocation < 0 || colorLocation === null || gl.getError() !== gl.NO_ERROR) { releaseResources(true); return false; }
      vertexArray = gl.createVertexArray();
      if (!vertexArray) { releaseResources(true); return false; }
      gl.bindVertexArray(vertexArray);
      gl.bindBuffer(gl.ARRAY_BUFFER, vertexBuffer);
      gl.enableVertexAttribArray(positionLocation);
      gl.vertexAttribPointer(positionLocation, 2, gl.FLOAT, false, 0, 0);
      gl.bindVertexArray(null);
      gl.clearColor(0, 0, 0, 0); gl.disable(gl.DEPTH_TEST); gl.enable(gl.BLEND);
      gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
      wrapper.appendChild(canvas);
      wrapper.classList.add('ambient-wave-webgl-active');
      startedAt = global.performance && global.performance.now ? global.performance.now() : Date.now();
      if (paused) pausedAt = startedAt;
      else animationFrame = global.requestAnimationFrame(render);
      return true;
    } catch (error) {
      releaseResources(true);
      return false;
    }
  }
  function pause() {
    if (paused) return;
    paused = true;
    if (animationFrame) { global.cancelAnimationFrame(animationFrame); animationFrame = 0; }
    if (canvas && gl) pausedAt = global.performance && global.performance.now ? global.performance.now() : Date.now();
  }
  function resume() {
    if (!paused) return;
    var now = global.performance && global.performance.now ? global.performance.now() : Date.now();
    if (pausedAt !== null) startedAt += Math.max(0, now - pausedAt);
    pausedAt = null;
    paused = false;
    if (canvas && gl && !lost && !document.hidden && !animationFrame) animationFrame = global.requestAnimationFrame(render);
  }
  function stop() { releaseResources(true); lost = false; }
    return {
      start: start,
      pause: pause,
      resume: resume,
      stop: stop,
      isActive: function() {
        return !!(canvas && gl && !lost && wrapper && wrapper.classList.contains('ambient-wave-webgl-active'));
      }
    };
  }

  global.AmbientWavesWebGL = createInstance();
  global.AmbientWavesWebGLFactory = { createInstance: createInstance };
})(window);
