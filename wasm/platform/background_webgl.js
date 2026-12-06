(function(g){
var layer=document.getElementById('background-layer');
var canvas=null,gl=null,program=null,vertexShader=null,fragmentShader=null,observer=null,resizeHandler=null,contextLostHandler=null;
function removeCanvas(){
  if(!canvas)return;
  canvas.width=0;
  canvas.height=0;
  if(canvas.parentNode)canvas.parentNode.removeChild(canvas);
  canvas=null;
}
function releaseResources(loseContext){
  if(observer){observer.disconnect();observer=null;}
  if(resizeHandler){g.removeEventListener('resize',resizeHandler);resizeHandler=null;}
  if(canvas&&contextLostHandler){canvas.removeEventListener('webglcontextlost',contextLostHandler);contextLostHandler=null;}
  if(gl){
    try{
      if(program)gl.deleteProgram(program);
      if(vertexShader)gl.deleteShader(vertexShader);
      if(fragmentShader)gl.deleteShader(fragmentShader);
      if(loseContext){
        var extension=gl.getExtension('WEBGL_lose_context');
        if(extension)extension.loseContext();
      }
    }catch(error){}
  }
  program=null;vertexShader=null;fragmentShader=null;gl=null;
  removeCanvas();
}
function fallback(){
  releaseResources(false);
  if(layer)layer.classList.add('background-css-fallback-active');
}
function compile(type,source){
  var shader=gl.createShader(type);
  gl.shaderSource(shader,source);
  gl.compileShader(shader);
  if(!gl.getShaderParameter(shader,gl.COMPILE_STATUS)){
    var error=gl.getShaderInfoLog(shader);
    gl.deleteShader(shader);
    throw error;
  }
  return shader;
}
function init(){
  if(!layer||canvas)return !!canvas;
  if(g._ambientWebGL2Supported!==true){
    layer.classList.add('background-css-fallback-active');
    return false;
  }
  canvas=document.createElement('canvas');
  canvas.id='background-webgl-canvas';
  canvas.setAttribute('aria-hidden','true');
  canvas.width=Math.max(1,g.innerWidth||1);
  canvas.height=Math.max(1,g.innerHeight||1);
  gl=canvas.getContext('webgl2');
  if(!gl){fallback();return false;}
  try{
    vertexShader=compile(gl.VERTEX_SHADER,'#version 300 es\nvoid main(){vec2 p=vec2(float((gl_VertexID<<1)&2),float(gl_VertexID&2));gl_Position=vec4(p*2.-1.,0.,1.);}');
    fragmentShader=compile(gl.FRAGMENT_SHADER,'#version 300 es\nprecision highp float;uniform vec3 topColor,bottomColor;uniform float height;out vec4 color;void main(){float t=clamp((.6-gl_FragCoord.y/height)/.6,0.,1.);color=vec4(mix(topColor,bottomColor,t),1.);}');
    program=gl.createProgram();
    gl.attachShader(program,vertexShader);
    gl.attachShader(program,fragmentShader);
    gl.linkProgram(program);
    if(!gl.getProgramParameter(program,gl.LINK_STATUS))throw gl.getProgramInfoLog(program);
    gl.useProgram(program);
    gl.viewport(0,0,canvas.width,canvas.height);
    function rgb(name){
      var value=getComputedStyle(document.body).getPropertyValue(name).trim();
      return [parseInt(value.slice(1,3),16)/255,parseInt(value.slice(3,5),16)/255,parseInt(value.slice(5,7),16)/255];
    }
    function draw(){
      if(!gl||!program||!canvas)return;
      gl.useProgram(program);
      gl.uniform3fv(gl.getUniformLocation(program,'topColor'),rgb('--theme-background'));
      gl.uniform3fv(gl.getUniformLocation(program,'bottomColor'),rgb('--theme-background-dark'));
      gl.uniform1f(gl.getUniformLocation(program,'height'),canvas.height);
      gl.drawArrays(gl.TRIANGLES,0,3);
    }
    draw();
    layer.appendChild(canvas);
    layer.classList.remove('background-css-fallback-active');
    observer=new MutationObserver(draw);
    observer.observe(document.body,{attributes:true,attributeFilter:['data-color-theme']});
    resizeHandler=function(){
      if(!gl||!canvas)return;
      canvas.width=Math.max(1,g.innerWidth||1);
      canvas.height=Math.max(1,g.innerHeight||1);
      gl.viewport(0,0,canvas.width,canvas.height);
      draw();
    };
    g.addEventListener('resize',resizeHandler);
    contextLostHandler=function(event){
      event.preventDefault();
      fallback();
      layer.classList.add('background-css-fallback-active');
    };
    canvas.addEventListener('webglcontextlost',contextLostHandler);
    g.ThemeBackgroundWebGL.update=draw;
    return true;
  }catch(error){
    console.error('[background_webgl.js]',error);
    fallback();
    return false;
  }
}
function destroy(){
  if(!canvas&&!gl)return;
  releaseResources(true);
  g.ThemeBackgroundWebGL.update=null;
}
if(!layer)return;
g.ThemeBackgroundWebGL={
  init:init,
  destroy:destroy,
  update:null,
  isActive:function(){return !!canvas&&!!gl;}
};
init();
})(window);
