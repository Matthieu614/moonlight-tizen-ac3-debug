#include "video_texture_renderer.hpp"

#include <cstring>
#include <string>

#include <emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/threading.h>

#include <GLES2/gl2ext.h>

#include "samsung/wasm/operation_result.h"

namespace {

constexpr char kVertexShader[] =
  "varying vec2 v_texCoord;               \n"
  "attribute vec4 a_position;             \n"
  "attribute vec2 a_texCoord;             \n"
  "uniform vec2 v_scale;                  \n"
  "void main()                            \n"
  "{                                      \n"
  "    v_texCoord = v_scale * a_texCoord; \n"
  "    gl_Position = a_position;          \n"
  "}";

constexpr char kFragmentShaderExternal[] =
  "#extension GL_OES_EGL_image_external : require       \n"
  "precision mediump float;                             \n"
  "varying vec2 v_texCoord;                             \n"
  "uniform samplerExternalOES s_texture;                \n"
  "void main()                                          \n"
  "{                                                    \n"
  "    gl_FragColor = texture2D(s_texture, v_texCoord); \n"
  "}";

GLuint CompileShader(GLenum type, const char* source) {
  const GLuint shader = glCreateShader(type);
  if (!shader) {
    return 0;
  }

  glShaderSource(shader, 1, &source, nullptr);
  glCompileShader(shader);

  GLint compiled = GL_FALSE;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
  if (compiled != GL_TRUE) {
    GLint logLength = 0;
    glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLength);
    std::string log(logLength > 1 ? static_cast<size_t>(logLength) : 1, '\0');
    glGetShaderInfoLog(shader, logLength, nullptr, log.data());
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] Shader compilation failed: %s", log.c_str());
    glDeleteShader(shader);
    return 0;
  }

  return shader;
}

} // namespace

VideoTextureRenderer::~VideoTextureRenderer() {
  Stop();
  if (m_Initialized && emscripten_is_main_runtime_thread()) {
    SDL_GL_MakeCurrent(m_Window, m_GlContext);
    DestroyGlResources();
    if (m_GlContext) {
      SDL_GL_DeleteContext(m_GlContext);
      m_GlContext = nullptr;
    }
    if (m_Window) {
      SDL_DestroyWindow(m_Window);
      m_Window = nullptr;
    }
    if (m_SdlInitialized) {
      SDL_QuitSubSystem(SDL_INIT_VIDEO);
      m_SdlInitialized = false;
    }
  }
}

bool VideoTextureRenderer::InitializeSurface(int width, int height) {
  if (m_Initialized) {
    if (SDL_GL_MakeCurrent(m_Window, m_GlContext) != 0) {
      emscripten_log(EM_LOG_ERROR, "[VideoTexture] Could not reactivate the existing WebGL context: %s", SDL_GetError());
      return false;
    }
    m_StreamWidth = width;
    m_StreamHeight = height;
    emscripten_set_canvas_element_size("#canvas", width, height);
    SDL_SetWindowSize(m_Window, width, height);
    glViewport(0, 0, width, height);
    SetCanvasVisible(true);
    return true;
  }
  if (!emscripten_is_main_runtime_thread() || width <= 0 || height <= 0) {
    emscripten_log(EM_LOG_ERROR,
      "[VideoTexture] Surface initialization requires the main thread and valid dimensions");
    return false;
  }

  m_StreamWidth = width;
  m_StreamHeight = height;
  emscripten_set_canvas_element_size("#canvas", width, height);

  if (SDL_Init(SDL_INIT_VIDEO) != 0) {
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] SDL_Init failed: %s", SDL_GetError());
    return false;
  }
  m_SdlInitialized = true;

  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
  SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
  SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
  SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);
  SDL_GL_SetSwapInterval(1);

  m_Window = SDL_CreateWindow(
    "Moonlight VideoTexture",
    SDL_WINDOWPOS_CENTERED,
    SDL_WINDOWPOS_CENTERED,
    width,
    height,
    SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN
  );
  if (!m_Window) {
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] SDL_CreateWindow failed: %s", SDL_GetError());
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    m_SdlInitialized = false;
    return false;
  }

  m_GlContext = SDL_GL_CreateContext(m_Window);
  if (!m_GlContext || SDL_GL_MakeCurrent(m_Window, m_GlContext) != 0) {
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] Could not create/make current the WebGL context: %s", SDL_GetError());
    if (m_GlContext) {
      SDL_GL_DeleteContext(m_GlContext);
      m_GlContext = nullptr;
    }
    SDL_DestroyWindow(m_Window);
    m_Window = nullptr;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    m_SdlInitialized = false;
    return false;
  }

  const char* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
  if (!extensions || std::strstr(extensions, "GL_OES_EGL_image_external") == nullptr) {
    emscripten_log(EM_LOG_ERROR,
      "[VideoTexture] GL_OES_EGL_image_external is not exposed by this WebGL context");
    SDL_GL_DeleteContext(m_GlContext);
    m_GlContext = nullptr;
    SDL_DestroyWindow(m_Window);
    m_Window = nullptr;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    m_SdlInitialized = false;
    return false;
  }

  glViewport(0, 0, width, height);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);

  if (!CreateProgram()) {
    DestroyGlResources();
    SDL_GL_DeleteContext(m_GlContext);
    m_GlContext = nullptr;
    SDL_DestroyWindow(m_Window);
    m_Window = nullptr;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    m_SdlInitialized = false;
    return false;
  }

  glGenTextures(1, &m_Texture);
  if (!m_Texture || glGetError() != GL_NO_ERROR) {
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] Could not allocate the external video texture");
    DestroyGlResources();
    SDL_GL_DeleteContext(m_GlContext);
    m_GlContext = nullptr;
    SDL_DestroyWindow(m_Window);
    m_Window = nullptr;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    m_SdlInitialized = false;
    return false;
  }

  m_Initialized = true;
  SetCanvasVisible(true);
  emscripten_log(EM_LOG_CONSOLE, "[VideoTexture] SDL2/WebGL 1 rendering surface initialized (%dx%d)", width, height);
  return true;
}

bool VideoTextureRenderer::CreateProgram() {
  const GLuint vertexShader = CompileShader(GL_VERTEX_SHADER, kVertexShader);
  const GLuint fragmentShader = CompileShader(GL_FRAGMENT_SHADER, kFragmentShaderExternal);
  if (!vertexShader || !fragmentShader) {
    if (vertexShader) glDeleteShader(vertexShader);
    if (fragmentShader) glDeleteShader(fragmentShader);
    return false;
  }

  m_Program = glCreateProgram();
  if (!m_Program) {
    glDeleteShader(vertexShader);
    glDeleteShader(fragmentShader);
    return false;
  }

  glAttachShader(m_Program, vertexShader);
  glAttachShader(m_Program, fragmentShader);
  glLinkProgram(m_Program);
  glDeleteShader(vertexShader);
  glDeleteShader(fragmentShader);

  GLint linked = GL_FALSE;
  glGetProgramiv(m_Program, GL_LINK_STATUS, &linked);
  if (linked != GL_TRUE) {
    GLint logLength = 0;
    glGetProgramiv(m_Program, GL_INFO_LOG_LENGTH, &logLength);
    std::string log(logLength > 1 ? static_cast<size_t>(logLength) : 1, '\0');
    glGetProgramInfoLog(m_Program, logLength, nullptr, log.data());
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] Program link failed: %s", log.c_str());
    glDeleteProgram(m_Program);
    m_Program = 0;
    return false;
  }

  static const GLfloat vertices[] = {
    -1.0f, -1.0f, -1.0f,  1.0f, 1.0f, -1.0f, 1.0f, 1.0f,
     0.0f,  1.0f,  0.0f,  0.0f, 1.0f,  1.0f, 1.0f, 0.0f
  };

  glGenBuffers(1, &m_VertexBuffer);
  glBindBuffer(GL_ARRAY_BUFFER, m_VertexBuffer);
  glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);

  glUseProgram(m_Program);
  glUniform1i(glGetUniformLocation(m_Program, "s_texture"), 0);
  m_TexcoordScaleLocation = glGetUniformLocation(m_Program, "v_scale");

  const GLint positionLocation = glGetAttribLocation(m_Program, "a_position");
  const GLint texcoordLocation = glGetAttribLocation(m_Program, "a_texCoord");
  if (!m_VertexBuffer || positionLocation < 0 || texcoordLocation < 0 ||
      m_TexcoordScaleLocation < 0 || glGetError() != GL_NO_ERROR) {
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] Failed to initialize shader attributes or vertex buffer");
    glUseProgram(0);
    return false;
  }

  glEnableVertexAttribArray(static_cast<GLuint>(positionLocation));
  glVertexAttribPointer(static_cast<GLuint>(positionLocation), 2, GL_FLOAT, GL_FALSE, 0, nullptr);
  glEnableVertexAttribArray(static_cast<GLuint>(texcoordLocation));
  glVertexAttribPointer(
    static_cast<GLuint>(texcoordLocation),
    2,
    GL_FLOAT,
    GL_FALSE,
    0,
    reinterpret_cast<const void*>(sizeof(GLfloat) * 8)
  );
  glUseProgram(0);
  return glGetError() == GL_NO_ERROR;
}

void VideoTextureRenderer::DestroyGlResources() {
  if (m_Texture) {
    glDeleteTextures(1, &m_Texture);
    m_Texture = 0;
  }
  if (m_VertexBuffer) {
    glDeleteBuffers(1, &m_VertexBuffer);
    m_VertexBuffer = 0;
  }
  if (m_Program) {
    glDeleteProgram(m_Program);
    m_Program = 0;
  }
}

void VideoTextureRenderer::SetCanvasVisible(bool visible) {
  if (visible) {
    EM_ASM({ document.documentElement.classList.add('video-texture-active'); });
  } else {
    EM_ASM({ document.documentElement.classList.remove('video-texture-active'); });
  }
}

void VideoTextureRenderer::Start(
  samsung::wasm::ElementaryMediaTrack* track,
  samsung::html::HTMLMediaElement* mediaElement
) {
  if (!m_Initialized || !track || !mediaElement) {
    return;
  }

  m_Generation.fetch_add(1, std::memory_order_acq_rel);
  m_Track.store(track, std::memory_order_release);
  m_MediaElement.store(mediaElement, std::memory_order_release);
  m_Active.store(true, std::memory_order_release);

  if (emscripten_is_main_runtime_thread()) {
    StartOnMainThread(static_cast<int>(reinterpret_cast<intptr_t>(this)));
  } else {
    emscripten_async_run_in_main_runtime_thread(
      EM_FUNC_SIG_VI,
      reinterpret_cast<void*>(StartOnMainThread),
      static_cast<int>(reinterpret_cast<intptr_t>(this))
    );
  }
}

void VideoTextureRenderer::StartOnMainThread(int rendererPointer) {
  auto* renderer = reinterpret_cast<VideoTextureRenderer*>(static_cast<intptr_t>(rendererPointer));
  if (!renderer || !renderer->m_Active.load(std::memory_order_acquire)) {
    return;
  }

  const uint32_t generation = renderer->m_Generation.load(std::memory_order_acquire);
  auto* track = renderer->m_Track.load(std::memory_order_acquire);
  auto* mediaElement = renderer->m_MediaElement.load(std::memory_order_acquire);
  if (!track || !mediaElement || !renderer->m_Initialized ||
      SDL_GL_MakeCurrent(renderer->m_Window, renderer->m_GlContext) != 0) {
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] Could not activate the rendering context for the video track");
    renderer->Stop();
    return;
  }

  track->RegisterCurrentGraphicsContext();
  mediaElement->Play([renderer, generation](samsung::wasm::OperationResult result) {
    if (!renderer->m_Active.load(std::memory_order_acquire) ||
        renderer->m_Generation.load(std::memory_order_acquire) != generation) {
      return;
    }
    if (result != samsung::wasm::OperationResult::kSuccess) {
      emscripten_log(EM_LOG_ERROR, "[VideoTexture] HTMLMediaElement::Play failed (%d)", static_cast<int>(result));
      renderer->Stop();
      return;
    }
    renderer->RequestNewVideoTexture(generation);
  });
}

void VideoTextureRenderer::RequestNewVideoTexture(uint32_t generation) {
  if (!m_Active.load(std::memory_order_acquire) ||
      m_Generation.load(std::memory_order_acquire) != generation) {
    return;
  }

  auto* track = m_Track.load(std::memory_order_acquire);
  if (!track) {
    return;
  }

  track->FillTextureWithNextFrame(m_Texture, [this, generation](samsung::wasm::OperationResult result) {
    if (!m_Active.load(std::memory_order_acquire) ||
        m_Generation.load(std::memory_order_acquire) != generation) {
      return;
    }
    if (result != samsung::wasm::OperationResult::kSuccess) {
      emscripten_log(EM_LOG_ERROR, "[VideoTexture] FillTextureWithNextFrame failed (%d)", static_cast<int>(result));
      return;
    }
    Draw(generation);
  });
}

void VideoTextureRenderer::Draw(uint32_t generation) {
  if (!m_Active.load(std::memory_order_acquire) ||
      m_Generation.load(std::memory_order_acquire) != generation) {
    return;
  }

  glViewport(0, 0, m_StreamWidth, m_StreamHeight);
  glClear(GL_COLOR_BUFFER_BIT);
  glUseProgram(m_Program);
  glUniform2f(m_TexcoordScaleLocation, 1.0f, 1.0f);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, m_Texture);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

  const GLenum error = glGetError();
  if (error != GL_NO_ERROR) {
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] GL draw failed (0x%x)", error);
    Stop();
    return;
  }

  auto* context = new FrameCallbackContext{this, generation};
  emscripten_request_animation_frame(&OnDrawTextureCompleted, context);
}

int VideoTextureRenderer::OnDrawTextureCompleted(double, void* contextPointer) {
  auto* context = static_cast<FrameCallbackContext*>(contextPointer);
  if (!context) {
    return EM_FALSE;
  }

  VideoTextureRenderer* renderer = context->renderer;
  const uint32_t generation = context->generation;
  delete context;

  if (renderer) {
    renderer->OnDrawCompleted(generation);
  }
  return EM_FALSE;
}

void VideoTextureRenderer::OnDrawCompleted(uint32_t generation) {
  if (!m_Active.load(std::memory_order_acquire) ||
      m_Generation.load(std::memory_order_acquire) != generation) {
    return;
  }

  auto* track = m_Track.load(std::memory_order_acquire);
  if (!track) {
    return;
  }

  track->RecycleTexture(m_Texture);
  RequestNewVideoTexture(generation);
}

void VideoTextureRenderer::Stop() {
  m_Active.store(false, std::memory_order_release);
  m_Generation.fetch_add(1, std::memory_order_acq_rel);
  m_Track.store(nullptr, std::memory_order_release);
  m_MediaElement.store(nullptr, std::memory_order_release);

  if (emscripten_is_main_runtime_thread()) {
    SetCanvasVisible(false);
  } else {
    emscripten_async_run_in_main_runtime_thread(
      EM_FUNC_SIG_VI,
      reinterpret_cast<void*>(HideCanvasOnMainThread),
      static_cast<int>(reinterpret_cast<intptr_t>(this))
    );
  }
}

void VideoTextureRenderer::HideCanvasOnMainThread(int rendererPointer) {
  auto* renderer = reinterpret_cast<VideoTextureRenderer*>(static_cast<intptr_t>(rendererPointer));
  if (renderer) {
    renderer->SetCanvasVisible(false);
  }
}
