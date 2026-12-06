#include "moonlight_wasm.hpp"

#include <cstdarg>
#include <cstring>
#include <string>

#include <emscripten.h>
#include <emscripten/threading.h>

void MoonlightInstance::ClStageStarting(int stage) {
  PostToJs(std::string("ProgressMsg: Starting ") + std::string(LiGetStageName(stage)) + std::string("..."));
}

void MoonlightInstance::ClStageFailed(int stage, int errorCode) {
  if (g_Instance && g_Instance->m_ConnectionCancelled) {
    return;
  }
  // Dedicated media setup errors are rendered by the stream termination transition.
  if (errorCode == ERROR_AUDIO_TRACK_NOT_SUPPORTED ||
      errorCode == ERROR_AUDIO_TRACK_ADD_FAILED ||
      errorCode == ERROR_VIDEO_TRACK_ADD_FAILED ||
      (stage == STAGE_VIDEO_STREAM_START &&
       (errorCode == ERROR_VIDEO_SETUP_FAILED || errorCode == ERROR_VIDEO_TRACK_NOT_SUPPORTED))) {
    return;
  }
  PostToJs(std::string("DialogMsg: ") + std::string(LiGetStageName(stage)) + std::string(" failed (error ") + std::to_string(errorCode) + std::string(")"));
}

void MoonlightInstance::ClConnectionStarted(void) {
  emscripten_sync_run_in_main_runtime_thread(EM_FUNC_SIG_V, onConnectionStarted);
}

void onStopStreamRequested();

void MoonlightInstance::ClConnectionTerminated(int errorCode) {
  // A graceful host termination is the same user action as selecting Stop Stream
  // or pressing the stop shortcut. Reuse that exact path so teardown ordering,
  // media cleanup, and the UI notification are identical.
  if (errorCode == ML_ERROR_GRACEFUL_TERMINATION) {
    emscripten_sync_run_in_main_runtime_thread(EM_FUNC_SIG_V, onStopStreamRequested);
    return;
  }

  // A host can terminate during startup while the TV is still waiting for the media
  // pipeline. Wake those waits so LiStartConnection returns before the stop thread joins it.
  g_Instance->CancelPendingSetup();

  // LiStopConnection must not run while LiStartConnection is active; the stop thread
  // handles teardown after startup returns.
  if (g_Instance->m_Running) {
    LiStopConnection();
  }

  emscripten_sync_run_in_main_runtime_thread(EM_FUNC_SIG_VI, onConnectionStopped, errorCode);
}

void MoonlightInstance::ClDisplayMessage(const char* message) {
  if (g_Instance && g_Instance->m_ConnectionCancelled) {
    return;
  }
  PostToJs(std::string("DialogMsg: ") + std::string(message));
}

void MoonlightInstance::ClDisplayTransientMessage(const char* message) {
  PostToJs(std::string("TransientMsg: ") + std::string(message));
}

void onConnectionStarted() {
  g_Instance->OnConnectionStarted(0);
}

void onConnectionStopped(int errorCode) {
  g_Instance->OnConnectionStopped(errorCode);
}

void onStopStreamRequested() {
  g_Instance->StopConnection();
}

void MoonlightInstance::ClLogMessage(const char* format, ...) {
#if MOONLIGHT_DEBUG_MODE
  va_list va;
  char message[1024];

  va_start(va, format);
  vsnprintf(message, sizeof(message), format, va);
  va_end(va);

  // fprintf(stderr, ...) processes message in parts, so logs from different
  // threads may interleave. Send whole message at once to minimize this.
  emscripten_log(EM_LOG_CONSOLE, "%s", message);
#else
  (void)format;
#endif
}

void MoonlightInstance::ClConnectionStatusUpdate(int connectionStatus) {
  if (g_Instance->m_DisableWarningsEnabled == false) {
    switch (connectionStatus) {
      case CONN_STATUS_OKAY:
        PostToJs(std::string("NoWarningMsg: ") + std::string("Connection to PC has been improved."));
        break;
      case CONN_STATUS_POOR:
        PostToJs(std::string("WarningMsg: ") + std::string("Slow connection to PC.\nReduce your bitrate!"));
        break;
      default:
        break;
    }
  }
}

CONNECTION_LISTENER_CALLBACKS MoonlightInstance::s_ClCallbacks = {
  .stageStarting = MoonlightInstance::ClStageStarting,
  .stageFailed = MoonlightInstance::ClStageFailed,
  .connectionStarted = MoonlightInstance::ClConnectionStarted,
  .connectionTerminated = MoonlightInstance::ClConnectionTerminated,
  .logMessage = MoonlightInstance::ClLogMessage,
  .rumble = MoonlightInstance::ClControllerRumble,
  .connectionStatusUpdate = MoonlightInstance::ClConnectionStatusUpdate,
};
