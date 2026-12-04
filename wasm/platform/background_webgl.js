(function(g){
var layer=document.getElementById('background-layer'),canvas,gl,program,top,bottom,observer;
function fallback(){if(canvas&&canvas.parentNode)canvas.remove();g.ThemeBackgroundWebGL=null;layer.classList.add('background-css-fallback-active');}
if(!layer)return;if(g._ambientWebGL2Supported!==true){fallback();return;}
canvas=document.createElement('canvas');canvas.id='background-webgl-canvas';canvas.setAttribute('aria-hidden','true');canvas.width=innerWidth;canvas.height=innerHeight;gl=canvas.getContext('webgl2');
if(!gl){fallback();return;}
function shader(type,source){var s=gl.createShader(type);gl.shaderSource(s,source);gl.compileShader(s);if(!gl.getShaderParameter(s,gl.COMPILE_STATUS))throw gl.getShaderInfoLog(s);return s;}
try{
var vs=shader(gl.VERTEX_SHADER,'#version 300 es\nout vec2 uv;void main(){vec2 p=vec2(float((gl_VertexID<<1)&2),float(gl_VertexID&2));uv=p*.5;gl_Position=vec4(p*2.-1.,0.,1.);}');
var fs=shader(gl.FRAGMENT_SHADER,'#version 300 es\nprecision mediump float;in vec2 uv;uniform vec3 a,b;out vec4 c;void main(){float t=clamp((.6-uv.y)/.6,0.,1.);c=vec4(mix(a,b,t),1.);}');
program=gl.createProgram();gl.attachShader(program,vs);gl.attachShader(program,fs);gl.linkProgram(program);if(!gl.getProgramParameter(program,gl.LINK_STATUS))throw gl.getProgramInfoLog(program);
gl.useProgram(program);gl.viewport(0,0,canvas.width,canvas.height);
function draw(){var s=getComputedStyle(document.body),rgb=function(v){var n=parseInt(s.getPropertyValue(v).trim().slice(1),16);return[(n>>16&255)/255,(n>>8&255)/255,(n&255)/255];};gl.uniform3fv(gl.getUniformLocation(program,'a'),rgb('--theme-background'));gl.uniform3fv(gl.getUniformLocation(program,'b'),rgb('--theme-background-dark'));gl.drawArrays(gl.TRIANGLES,0,3);}
draw();layer.classList.remove('background-css-fallback-active');layer.appendChild(canvas);observer=new MutationObserver(draw);observer.observe(document.body,{attributes:true,attributeFilter:['data-color-theme']});g.addEventListener('resize',function(){canvas.width=innerWidth;canvas.height=innerHeight;gl.viewport(0,0,canvas.width,canvas.height);draw();});canvas.addEventListener('webglcontextlost',function(e){e.preventDefault();observer.disconnect();fallback();},false);g.ThemeBackgroundWebGL={update:draw};
}catch(e){console.error('[background_webgl.js]',e);fallback();}
})(window);
