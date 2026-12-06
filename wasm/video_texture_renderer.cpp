#include "video_texture_renderer.hpp"

#include <string>

#include <emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/threading.h>

#include <GLES3/gl3ext.h>

#include "samsung/wasm/operation_result.h"

namespace {

constexpr char kVertexShader[] =
  "#version 300 es                          \n"
  "in vec4 a_position;                       \n"
  "in vec2 a_texCoord;                       \n"
  "out vec2 v_texCoord;                      \n"
  "uniform vec2 v_scale;                     \n"
  "void main()                               \n"
  "{                                         \n"
  "    v_texCoord = v_scale * a_texCoord;    \n"
  "    gl_Position = a_position;             \n"
  "}";

constexpr char kFragmentShaderExternal[] =
  "#version 300 es                                           \n"
  "#extension GL_OES_EGL_image_external_essl3 : require      \n"
  "precision mediump float;                                  \n"
  "in vec2 v_texCoord;                                       \n"
  "uniform samplerExternalOES s_texture;                     \n"
  "out vec4 fragColor;                                       \n"
  "void main()                                               \n"
  "{                                                         \n"
  "    fragColor = texture(s_texture, v_texCoord);           \n"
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
    if (SDL_GL_MakeCurrent(m_Window, m_GlContext) == 0) {
      DestroyGlResources();
    }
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

  if (SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3) != 0 ||
      SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0) != 0 ||
      SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1) != 0 ||
      SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0) != 0 ||
      SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0) != 0) {
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] Could not configure the GLES 3 context: %s", SDL_GetError());
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    m_SdlInitialized = false;
    return false;
  }
  if (SDL_GL_SetSwapInterval(1) != 0) {
    emscripten_log(EM_LOG_WARN, "[VideoTexture] Could not enable the swap interval: %s", SDL_GetError());
  }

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

  GLint glMajorVersion = 0;
  glGetIntegerv(GL_MAJOR_VERSION, &glMajorVersion);
  const GLubyte* glVersion = glGetString(GL_VERSION);
  const GLenum versionQueryError = glGetError();
  if (versionQueryError != GL_NO_ERROR || glMajorVersion < 3) {
    emscripten_log(EM_LOG_ERROR,
      "[VideoTexture] WebGL 2 / GLES 3 is required (GL_VERSION=%s, major=%d, error=0x%x)",
      glVersion ? reinterpret_cast<const char*>(glVersion) : "unavailable",
      glMajorVersion, versionQueryError);
    SDL_GL_DeleteContext(m_GlContext);
    m_GlContext = nullptr;
    SDL_DestroyWindow(m_Window);
    m_Window = nullptr;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    m_SdlInitialized = false;
    return false;
  }
  emscripten_log(EM_LOG_CONSOLE, "[VideoTexture] OpenGL context: %s",
    glVersion ? reinterpret_cast<const char*>(glVersion) : "unknown");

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
  emscripten_log(EM_LOG_CONSOLE, "[VideoTexture] SDL2/WebGL 2 rendering surface initialized (%dx%d)", width, height);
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
  const GLint textureLocation = glGetUniformLocation(m_Program, "s_texture");
  m_TexcoordScaleLocation = glGetUniformLocation(m_Program, "v_scale");

  const GLint positionLocation = glGetAttribLocation(m_Program, "a_position");
  const GLint texcoordLocation = glGetAttribLocation(m_Program, "a_texCoord");
  if (!m_VertexBuffer || textureLocation < 0 || positionLocation < 0 ||
      texcoordLocation < 0 || m_TexcoordScaleLocation < 0 ||
      glGetError() != GL_NO_ERROR) {
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] Failed to initialize shader attributes or vertex buffer");
    glUseProgram(0);
    return false;
  }
  glUniform1i(textureLocation, 0);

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

  const uint32_t generation = m_Generation.fetch_add(1, std::memory_order_acq_rel) + 1;
  m_Track.store(track, std::memory_order_release);
  m_MediaElement.store(mediaElement, std::memory_order_release);
  m_Active.store(true, std::memory_order_release);

  if (emscripten_is_main_runtime_thread()) {
    StartOnMainThread(
      static_cast<int>(reinterpret_cast<intptr_t>(this)),
      static_cast<int>(generation)
    );
  } else {
    emscripten_async_run_in_main_runtime_thread(
      EM_FUNC_SIG_VII,
      StartOnMainThread,
      static_cast<int>(reinterpret_cast<intptr_t>(this)),
      static_cast<int>(generation)
    );
  }
}

void VideoTextureRenderer::StartOnMainThread(int rendererPointer, int generationValue) {
  auto* renderer = reinterpret_cast<VideoTextureRenderer*>(static_cast<intptr_t>(rendererPointer));
  const uint32_t generation = static_cast<uint32_t>(generationValue);
  if (!renderer || !renderer->m_Active.load(std::memory_order_acquire) ||
      renderer->m_Generation.load(std::memory_order_acquire) != generation) {
    return;
  }
  auto* track = renderer->m_Track.load(std::memory_order_acquire);
  auto* mediaElement = renderer->m_MediaElement.load(std::memory_order_acquire);
  if (!track || !mediaElement || !renderer->m_Initialized ||
      SDL_GL_MakeCurrent(renderer->m_Window, renderer->m_GlContext) != 0) {
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] Could not activate the rendering context for the video track");
    renderer->Stop();
    return;
  }

  const auto registerResult = track->RegisterCurrentGraphicsContext();
  if (!registerResult) {
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] RegisterCurrentGraphicsContext failed (%d)",
      static_cast<int>(registerResult.operation_result));
    renderer->Stop();
    return;
  }

  if (!mediaElement->IsPaused()) {
    renderer->RequestNewVideoTexture(generation);
    return;
  }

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
  if (!emscripten_is_main_runtime_thread() ||
      SDL_GL_MakeCurrent(m_Window, m_GlContext) != 0) {
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] FillTextureWithNextFrame requires the current main-thread GLES context");
    Stop();
    return;
  }

  const auto requestResult = track->FillTextureWithNextFrame(m_Texture, [this, generation](samsung::wasm::OperationResult result) {
    if (!m_Active.load(std::memory_order_acquire) ||
        m_Generation.load(std::memory_order_acquire) != generation) {
      return;
    }
    if (result != samsung::wasm::OperationResult::kSuccess) {
      emscripten_log(EM_LOG_ERROR, "[VideoTexture] FillTextureWithNextFrame callback failed (%d)", static_cast<int>(result));
      Stop();
      return;
    }
    Draw(generation);
  });
  if (!requestResult) {
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] FillTextureWithNextFrame request failed (%d)",
      static_cast<int>(requestResult.operation_result));
    Stop();
  }
}

void VideoTextureRenderer::Draw(uint32_t generation) {
  if (!m_Active.load(std::memory_order_acquire) ||
      m_Generation.load(std::memory_order_acquire) != generation) {
    return;
  }

  if (SDL_GL_MakeCurrent(m_Window, m_GlContext) != 0) {
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] Could not make the GLES 3 context current before drawing: %s", SDL_GetError());
    Stop();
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
    auto* track = m_Track.load(std::memory_order_acquire);
    if (track && SDL_GL_MakeCurrent(m_Window, m_GlContext) == 0) {
      const auto recycleResult = track->RecycleTexture(m_Texture);
      if (!recycleResult) {
        emscripten_log(EM_LOG_ERROR, "[VideoTexture] RecycleTexture after draw failure failed (%d)",
          static_cast<int>(recycleResult.operation_result));
      }
    }
    Stop();
    return;
  }

  auto* context = new FrameCallbackContext{this, generation};
  m_PendingFrameCallback = context;
  m_AnimationFrameId = emscripten_request_animation_frame(&OnDrawTextureCompleted, context);
  if (m_AnimationFrameId < 0) {
    m_PendingFrameCallback = nullptr;
    delete context;
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] Could not schedule the frame presentation callback");
    auto* track = m_Track.load(std::memory_order_acquire);
    if (track) {
      const auto recycleResult = track->RecycleTexture(m_Texture);
      if (!recycleResult) {
        emscripten_log(EM_LOG_ERROR, "[VideoTexture] RecycleTexture after RAF scheduling failure failed (%d)",
          static_cast<int>(recycleResult.operation_result));
      }
    }
    Stop();
  }
}

int VideoTextureRenderer::OnDrawTextureCompleted(double, void* contextPointer) {
  auto* context = static_cast<FrameCallbackContext*>(contextPointer);
  if (!context) {
    return EM_FALSE;
  }

  VideoTextureRenderer* renderer = context->renderer;
  const uint32_t generation = context->generation;
  if (renderer && renderer->m_PendingFrameCallback == context) {
    renderer->m_PendingFrameCallback = nullptr;
    renderer->m_AnimationFrameId = -1;
  }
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
  if (!emscripten_is_main_runtime_thread() ||
      SDL_GL_MakeCurrent(m_Window, m_GlContext) != 0) {
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] Could not activate the GLES context before recycling the frame");
    Stop();
    return;
  }

  const auto recycleResult = track->RecycleTexture(m_Texture);
  if (!recycleResult) {
    emscripten_log(EM_LOG_ERROR, "[VideoTexture] RecycleTexture failed (%d)",
      static_cast<int>(recycleResult.operation_result));
    Stop();
    return;
  }
  RequestNewVideoTexture(generation);
}

void VideoTextureRenderer::CancelPendingFrameCallback() {
  // A pending frame has not reached the post-presentation RAF callback yet.
  // Cancel its callback before releasing the callback context; the track is
  // being stopped/closed and must not be recycled ahead of presentation.
  if (m_AnimationFrameId >= 0) {
    emscripten_cancel_animation_frame(static_cast<int>(m_AnimationFrameId));
    m_AnimationFrameId = -1;
  }
  if (m_PendingFrameCallback) {
    delete m_PendingFrameCallback;
    m_PendingFrameCallback = nullptr;
  }
}

void VideoTextureRenderer::Stop() {
  m_Active.store(false, std::memory_order_release);
  const uint32_t generation = m_Generation.fetch_add(1, std::memory_order_acq_rel) + 1;
  if (emscripten_is_main_runtime_thread()) {
    CancelPendingFrameCallback();
    m_Track.store(nullptr, std::memory_order_release);
    m_MediaElement.store(nullptr, std::memory_order_release);
    SetCanvasVisible(false);
  } else {
    emscripten_sync_run_in_main_runtime_thread(
      EM_FUNC_SIG_VII,
      HideCanvasOnMainThread,
      static_cast<int>(reinterpret_cast<intptr_t>(this)),
      static_cast<int>(generation)
    );
  }
}

void VideoTextureRenderer::HideCanvasOnMainThread(int rendererPointer, int generationValue) {
  auto* renderer = reinterpret_cast<VideoTextureRenderer*>(static_cast<intptr_t>(rendererPointer));
  if (renderer &&
      !renderer->m_Active.load(std::memory_order_acquire) &&
      renderer->m_Generation.load(std::memory_order_acquire) ==
        static_cast<uint32_t>(generationValue)) {
    renderer->CancelPendingFrameCallback();
    renderer->m_Track.store(nullptr, std::memory_order_release);
    renderer->m_MediaElement.store(nullptr, std::memory_order_release);
    renderer->SetCanvasVisible(false);
  }
}
