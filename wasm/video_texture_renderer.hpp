#pragma once

#include <atomic>
#include <cstdint>

#include <GLES3/gl3.h>
#include <SDL.h>

#include "samsung/wasm/elementary_media_track.h"
#include "samsung/html/html_media_element.h"

class VideoTextureRenderer {
 public:
  VideoTextureRenderer() = default;
  ~VideoTextureRenderer();

  VideoTextureRenderer(const VideoTextureRenderer&) = delete;
  VideoTextureRenderer& operator=(const VideoTextureRenderer&) = delete;

  // Creates the SDL2/WebGL 2 (GLES 3) surface and all GL objects. Must be called on
  // Emscripten's main runtime thread, before the EMSS source is constructed.
  bool InitializeSurface(int width, int height);

  // Starts presenting frames from an already-open Samsung video track.
  // This method may be called from an EMSS callback on another thread.
  void Start(
    samsung::wasm::ElementaryMediaTrack* track,
    samsung::html::HTMLMediaElement* mediaElement
  );

  // Invalidates pending frame callbacks. The GL context is retained for reuse
  // by subsequent streaming sessions.
  void Stop();

  bool IsInitialized() const { return m_Initialized; }

 private:
  struct FrameCallbackContext {
    VideoTextureRenderer* renderer;
    uint32_t generation;
  };

  static void StartOnMainThread(int rendererPointer, int generation);
  static void HideCanvasOnMainThread(int rendererPointer, int generation);
  static int OnDrawTextureCompleted(double time, void* context);
  void CancelPendingFrameCallback();

  bool CreateProgram();
  void DestroyGlResources();
  void SetCanvasVisible(bool visible);
  void RequestNewVideoTexture(uint32_t generation);
  void Draw(uint32_t generation);
  void OnDrawCompleted(uint32_t generation);

  std::atomic<bool> m_Active{false};
  std::atomic<uint32_t> m_Generation{0};
  std::atomic<samsung::wasm::ElementaryMediaTrack*> m_Track{nullptr};
  std::atomic<samsung::html::HTMLMediaElement*> m_MediaElement{nullptr};

  bool m_Initialized{false};
  int m_StreamWidth{0};
  int m_StreamHeight{0};
  bool m_SdlInitialized{false};
  SDL_Window* m_Window{nullptr};
  SDL_GLContext m_GlContext{nullptr};

  GLuint m_Texture{0};
  GLuint m_VertexBuffer{0};
  GLuint m_Program{0};
  GLint m_TexcoordScaleLocation{-1};
  long m_AnimationFrameId{-1};
  FrameCallbackContext* m_PendingFrameCallback{nullptr};
};
