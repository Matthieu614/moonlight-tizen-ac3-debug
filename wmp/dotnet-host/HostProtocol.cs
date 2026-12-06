using System;
using System.Diagnostics;
using System.Globalization;
using System.Collections.Generic;
using System.IO;
using System.Text;
using System.Runtime.InteropServices;
using System.Threading;
using Tizen.Applications;
using Tizen.Applications.Messages;

namespace MoonlightWmpHost
{
    // Implements the existing moonlight-wmp/1 contract. The engine remains
    // the authority for running state and termination; this worker only
    // serializes lifecycle calls and forwards native events to the WebApp.
    internal static class HostProtocol
    {
        private const string Protocol = "moonlight-wmp/1";
        private const string WebAppId = "MoonLightS.MoonlightWasm";
        private const string ControlPortName = "MoonlightWmpControl";
        private const string SupervisorAppId = "MoonLightS.WmpSupervisor";
        private const string SupervisorControlPortName = "MoonlightWmpSupervisorControl";
        private const int StartupTimeoutSeconds = 15;

        private static readonly object Gate = new object();
        // Ensures an in-flight overlay sampling pass completes before a hide
        // transition is published to the WebApp.
        private static readonly object StatsCollectionGate = new object();
        private static readonly object StatsToggleGate = new object();
        private static readonly AutoResetEvent StatsStateChanged = new AutoResetEvent(false);
        // Native libgamestream HTTP state is process-global. Serialize HTTP
        // operations, while allowing cancel_request to interrupt an active call.
        private static readonly object NativeHttpGate = new object();
        private static readonly object NativeHttpActivityGate = new object();
        private static readonly ManualResetEvent NativeHttpIdle = new ManualResetEvent(true);
        private static int _nativeHttpPendingOperations;
        private static MessagePort _port;
        private static EngineApi _engine;
        private static Thread _worker;
        private static bool _workerActive;
        private static bool _stopRequested;
        private static bool _statsEnabled;
        private static bool _statsSnapshotPending;
        private static bool _ready;
        private static string _esplusState = "unknown";
        private static string _esplusFamily = "none";
        private static string _loadError;
        private static string _diagnosticTracePath;
        private static readonly Queue<string> StageMessages = new Queue<string>();
        private static readonly Queue<string> ConnectionStatusMessages = new Queue<string>();
        private static bool _connectionStatusDispatchScheduled;
        private static readonly Queue<string> DiagnosticLogs = new Queue<string>();
        private const int DiagnosticLogCapacity = 256;
        private const int DiagnosticLogLineLimit = 384;
        private static long _diagnosticLogSequence;
        private static long _diagnosticLogSentSequence;
        // Native callbacks only enqueue diagnostics. A ThreadPool worker forwards
        // them over MessagePort so no IPC or blocking work runs on native threads.
        private static int _diagnosticDispatchScheduled;
        // Serializes snapshot-and-send so concurrent timer, callback and request drains
        // cannot overtake one another after advancing the per-queue sent cursors.
        private static readonly object DiagnosticDispatchGate = new object();
        private static readonly Queue<string> NativeDiagnosticLogs = new Queue<string>();
        private const int NativeDiagnosticLogCapacity = 512;
        private static long _nativeDiagnosticLogDroppedCount;
        private const int NativeDiagnosticLogLineLimit = 512;
        private static long _nativeDiagnosticLogSequence;
        private static long _nativeDiagnosticLogSentSequence;
        // This queue is intentionally protected by a different lock from Gate.
        // It remains readable when the ordinary native-log callback is blocked.
        private static readonly object NativeDiagnosticMarkerGate = new object();
        private static readonly Queue<string> NativeDiagnosticMarkerLogs = new Queue<string>();
        private const int NativeDiagnosticMarkerCapacity = 512;
        private static long _nativeDiagnosticMarkerDroppedCount;
        private static long _nativeDiagnosticMarkerSequence;
        private static long _nativeDiagnosticMarkerSentSequence;
        private static bool _stageDispatchScheduled;
        private static string _stageAppId;
        private static string _stageRemotePort;
        private static string _activeSessionAppId;
        private static string _activeSessionRemotePort;

        // Native callbacks only enqueue bounded records. This file is written by
        // the managed diagnostic dispatcher, never from a packet/native callback.
        internal static void InitializeDiagnosticStorage(string directory)
        {
            if (String.IsNullOrEmpty(directory)) return;
            try
            {
                Directory.CreateDirectory(directory);
                _diagnosticTracePath = Path.Combine(directory, "esplus-startup.log");
                File.WriteAllText(_diagnosticTracePath,
                    "=== WMP service diagnostic session " +
                    DateTime.UtcNow.ToString("o", CultureInfo.InvariantCulture) +
                    " pid=" + Process.GetCurrentProcess().Id.ToString(CultureInfo.InvariantCulture) +
                    " ===" + Environment.NewLine, Encoding.UTF8);
            }
            catch (Exception ex)
            {
                _diagnosticTracePath = null;
                Log.Error("WMP persistent diagnostic trace initialization failed: " + ex);
            }
        }

        private const int DiagnosticLogMaxBytes = 2 * 1024 * 1024;
        private static readonly object DiagnosticFileGate = new object();

        private static void AppendBoundedDiagnosticLog(string path, byte[] appendBytes)
        {
            if (appendBytes == null || appendBytes.Length == 0) return;
            lock (DiagnosticFileGate)
            {
                try
                {
                    long currentLength = File.Exists(path) ? new FileInfo(path).Length : 0;
                    if (currentLength + appendBytes.Length <= DiagnosticLogMaxBytes)
                    {
                        using (FileStream stream = new FileStream(
                            path, FileMode.Append, FileAccess.Write, FileShare.Read))
                            stream.Write(appendBytes, 0, appendBytes.Length);
                        return;
                    }

                    byte[] existingBytes = File.Exists(path) ? File.ReadAllBytes(path) : new byte[0];
                    byte[] combined = new byte[existingBytes.Length + appendBytes.Length];
                    Buffer.BlockCopy(existingBytes, 0, combined, 0, existingBytes.Length);
                    Buffer.BlockCopy(appendBytes, 0, combined, existingBytes.Length, appendBytes.Length);

                    byte[] marker = Encoding.UTF8.GetBytes(
                        "[WMP] Earlier diagnostic lines truncated to enforce the 2 MiB log limit." +
                        Environment.NewLine);
                    int keepLength = DiagnosticLogMaxBytes - marker.Length;
                    int start = Math.Max(0, combined.Length - keepLength);
                    while (start < combined.Length && start > 0 && combined[start - 1] != (byte)'\n')
                        start++;

                    int tailLength = combined.Length - start;
                    byte[] bounded = new byte[marker.Length + tailLength];
                    Buffer.BlockCopy(marker, 0, bounded, 0, marker.Length);
                    Buffer.BlockCopy(combined, start, bounded, marker.Length, tailLength);
                    File.WriteAllBytes(path, bounded);
                }
                catch (Exception ex)
                {
                    Log.Error("WMP persistent diagnostic trace bounded append failed: " + ex.Message);
                }
            }
        }

        private static void PersistDiagnosticLines(string source, string[] lines, int start)
        {
            string path = _diagnosticTracePath;
            if (String.IsNullOrEmpty(path) || lines == null || start >= lines.Length) return;
            try
            {
                StringBuilder output = new StringBuilder();
                for (int i = Math.Max(0, start); i < lines.Length; i++)
                    output.Append('[').Append(source).Append("] ").Append(lines[i])
                        .Append(Environment.NewLine);
                if (output.Length != 0)
                    AppendBoundedDiagnosticLog(path, Encoding.UTF8.GetBytes(output.ToString()));
            }
            catch (Exception ex)
            {
                Log.Error("WMP persistent diagnostic trace append failed: " + ex.Message);
            }
        }

        private sealed class StartRequest
        {
            internal string Host;
            internal string Rikey;
            internal string AppVersion;
            internal string GfeVersion;
            internal string RtspUrl;
            internal string VideoCodec;
            internal string AudioConfig;
            internal int AudioEnabled;
            internal int AudioSyncEnabled;
            internal int Width;
            internal int Height;
            internal int Fps;
            internal int Bitrate;
            internal int RikeyId;
            internal int CodecMode;
            internal int Hdr;
            internal int FullRange;
            internal int OpticalOutputEnabled;
            internal int AudioPlaybackMode;
            internal int PerformanceStats;
            internal int FramePacing;
            internal int GameMode;
            internal int DisableWarnings;
            internal int DebugMode;
            internal int DeferExitUntilReleased;
        }

        internal static bool NotifySupervisorStartupWatchdog(int timeoutSeconds)
        {
            try
            {
                if (_port == null)
                    throw new InvalidOperationException("WMP control port is unavailable");
                var message = new Bundle();
                message.AddItem("protocol", "moonlight-wmp-supervisor/1");
                message.AddItem("command", "arm_startup_watchdog");
                message.AddItem("targetPid", Process.GetCurrentProcess().Id.ToString(CultureInfo.InvariantCulture));
                message.AddItem("timeoutSeconds", timeoutSeconds.ToString(CultureInfo.InvariantCulture));
                _port.Send(message, SupervisorAppId, SupervisorControlPortName, true);
                Log.Info("WMP_LIFECYCLE supervisor_startup_watchdog_armed timeout_seconds=" +
                    timeoutSeconds.ToString(CultureInfo.InvariantCulture));
                return true;
            }
            catch (Exception ex)
            {
                Log.Error("WMP_LIFECYCLE supervisor_startup_watchdog_arm_failed " + ex);
                return false;
            }
        }

        internal static bool NotifySupervisorStartupReady()
        {
            try
            {
                if (_port == null)
                    throw new InvalidOperationException("WMP control port is unavailable");
                var message = new Bundle();
                message.AddItem("protocol", "moonlight-wmp-supervisor/1");
                message.AddItem("command", "startup_ready");
                _port.Send(message, SupervisorAppId, SupervisorControlPortName, true);
                Log.Info("WMP_LIFECYCLE supervisor_startup_watchdog_disarmed");
                return true;
            }
            catch (Exception ex)
            {
                Log.Error("WMP_LIFECYCLE supervisor_startup_watchdog_disarm_failed " + ex);
                return false;
            }
        }

        private static void NotifySupervisorStartupFinished()
        {
            try
            {
                if (_port == null)
                    throw new InvalidOperationException("WMP control port is unavailable");
                var message = new Bundle();
                message.AddItem("protocol", "moonlight-wmp-supervisor/1");
                message.AddItem("command", "startup_finished");
                _port.Send(message, SupervisorAppId, SupervisorControlPortName, true);
                Log.Info("WMP_LIFECYCLE supervisor_startup_watchdog_cancelled_after_cleanup");
            }
            catch (Exception ex)
            {
                Log.Error("WMP_LIFECYCLE supervisor_startup_watchdog_cancel_failed " + ex);
            }
        }

        internal static void NotifySupervisorExpectedExit(string reason)
        {
            try
            {
                if (_port == null)
                {
                    Log.Error("WMP_LIFECYCLE supervisor_expected_exit_not_sent reason=control_port_unavailable");
                    return;
                }
                var message = new Bundle();
                message.AddItem("protocol", "moonlight-wmp-supervisor/1");
                message.AddItem("command", "expect_exit");
                message.AddItem("detail", reason ?? "WMP requested orderly process exit");
                _port.Send(message, SupervisorAppId, SupervisorControlPortName, true);
                Log.Info("WMP_LIFECYCLE supervisor_expected_exit_sent detail=" +
                    (reason ?? "WMP requested orderly process exit"));
            }
            catch (Exception ex)
            {
                Log.Error("WMP_LIFECYCLE supervisor_expected_exit_send_failed " + ex);
            }
        }

        internal static string GetLifecycleSnapshot()
        {
            lock (Gate)
            {
                return "ready=" + (_ready ? "1" : "0") +
                    ",engineLoaded=" + (_engine != null ? "1" : "0") +
                    ",workerActive=" + (_workerActive ? "1" : "0") +
                    ",stopRequested=" + (_stopRequested ? "1" : "0");
            }
        }

        internal static void Start()
        {
            Log.Info("WMP_LIFECYCLE control_port_start_enter");
            _ready = false;
            _port = new MessagePort(ControlPortName, true);
            _port.MessageReceived += OnMessage;
            _port.Listen();
            Log.Info("WMP_LIFECYCLE control_port_listening name=" + ControlPortName);
        }

        internal static void UpdateEngine(
            EngineApi engine, string esplusState, string esplusFamily, string loadError)
        {
            lock (Gate)
            {
                _engine = engine;
                _esplusState = esplusState ?? "unknown";
                _esplusFamily = esplusFamily ?? "none";
                _loadError = loadError;
                _ready = true;
            }
            Log.Info("WMP_LIFECYCLE engine_status_published engine=" +
                (engine != null ? "loaded" : "unavailable") +
                " esplus=" + _esplusState + " family=" + _esplusFamily +
                " loadError=" + (_loadError ?? "<none>"));
        }

        // Last-chance managed exception reporting. Normal session exceptions
        // are handled by RunSession; this covers unhandled managed failures
        // elsewhere while the process and MessagePort are still available.
        internal static void ReportUnhandledProcessException(object exceptionObject)
        {
            string detail = exceptionObject == null
                ? "Unknown unhandled managed exception"
                : exceptionObject.ToString();
            Log.Error("WMP unhandled process exception: " + detail);

            string appId = _activeSessionAppId;
            string remotePort = _activeSessionRemotePort;
            if (!String.IsNullOrEmpty(appId) && !String.IsNullOrEmpty(remotePort))
            {
                try
                {
                    Event(appId, remotePort, "streamTerminated: -1",
                        "WMP host process terminated after an unhandled managed exception: " + detail);
                }
                catch (Exception reportError)
                {
                    Log.Error("WMP unhandled exception could not be forwarded to Moonlight: " +
                        reportError);
                }
            }
        }

        internal static void Shutdown()
        {
            _ready = false;
            Thread worker;
            lock (Gate)
            {
                _stopRequested = true;
                worker = _worker;
            }

            if (worker != null && worker.IsAlive)
                worker.Join();

            // RunSession owns engine shutdown on every session exit path.
            // OnTerminate only joins the worker and releases the control port.

            if (_port != null)
            {
                try { _port.StopListening(); }
                catch (Exception ex) { Log.Error("control port stop failed: " + ex.Message); }
                try { _port.Dispose(); }
                catch (Exception ex) { Log.Error("control port dispose failed: " + ex.Message); }
                _port = null;
            }
        }

        private static string Item(Bundle bundle, string key)
        {
            return bundle != null && bundle.Contains(key)
                ? bundle.GetItem<string>(key)
                : null;
        }

        private static string Arg(Bundle bundle, string name)
        {
            return Item(bundle, "arg_" + name);
        }

        private static bool TryInt(string value, out int result)
        {
            return Int32.TryParse(value, NumberStyles.Integer,
                CultureInfo.InvariantCulture, out result);
        }

        private static bool TryUInt(string value, out uint result)
        {
            return UInt32.TryParse(value, NumberStyles.Integer,
                CultureInfo.InvariantCulture, out result);
        }

        private static void HandleInputCommand(string command, Bundle bundle)
        {
            if (_engine == null || _engine.Running() == 0) return;
            int a, b, c, d, e, f, g, h, i;
            uint buttons;
            if (command == "input_key")
            {
                if (TryInt(Arg(bundle, "keyCode"), out a) &&
                    TryInt(Arg(bundle, "keyAction"), out b) &&
                    TryInt(Arg(bundle, "modifiers"), out c))
                    _engine.SendKey(a, b, c);
                return;
            }
            if (command == "mouse_move")
            {
                if (TryInt(Arg(bundle, "deltaX"), out a) &&
                    TryInt(Arg(bundle, "deltaY"), out b))
                    _engine.SendMouseMove(a, b);
                return;
            }
            if (command == "mouse_button")
            {
                if (TryInt(Arg(bundle, "button"), out a) &&
                    TryInt(Arg(bundle, "pressed"), out b))
                    _engine.SendMouseButton(a, b != 0 ? 1 : 0);
                return;
            }
            if (command == "mouse_scroll")
            {
                if (TryInt(Arg(bundle, "amount"), out a))
                    _engine.SendMouseScroll(a);
                return;
            }
            if (command == "gamepad_arrival")
            {
                if (TryInt(Arg(bundle, "index"), out a) &&
                    TryInt(Arg(bundle, "activeMask"), out b) &&
                    TryInt(Arg(bundle, "type"), out c) &&
                    TryUInt(Arg(bundle, "supportedButtons"), out buttons) &&
                    TryInt(Arg(bundle, "capabilities"), out d))
                    _engine.GamepadArrival(a, b, c, buttons, d);
                return;
            }
            if (command == "gamepad_state")
            {
                if (TryInt(Arg(bundle, "index"), out a) &&
                    TryInt(Arg(bundle, "activeMask"), out b) &&
                    TryInt(Arg(bundle, "buttons"), out c) &&
                    TryInt(Arg(bundle, "leftTrigger"), out d) &&
                    TryInt(Arg(bundle, "rightTrigger"), out e) &&
                    TryInt(Arg(bundle, "lsX"), out f) &&
                    TryInt(Arg(bundle, "lsY"), out g) &&
                    TryInt(Arg(bundle, "rsX"), out h) &&
                    TryInt(Arg(bundle, "rsY"), out i))
                    _engine.GamepadState(a, b, c, d, e, f, g, h, i);
            }
        }

        private static bool TryBool(string value, out int result)
        {
            if (value == "true" || value == "1") { result = 1; return true; }
            if (value == "false" || value == "0") { result = 0; return true; }
            result = 0;
            return false;
        }

        private static bool IsHexKey(string value)
        {
            if (value == null || value.Length != 32) return false;
            for (int i = 0; i < value.Length; i++)
            {
                char c = value[i];
                if (!((c >= '0' && c <= '9') ||
                      (c >= 'a' && c <= 'f') ||
                      (c >= 'A' && c <= 'F')))
                    return false;
            }
            return true;
        }

        private static bool ParseStart(Bundle bundle, out StartRequest request, out string invalidField)
        {
            request = null;
            invalidField = null;
            var value = new StartRequest();
            value.Host = Arg(bundle, "host");
            value.Rikey = Arg(bundle, "rikey");
            value.AppVersion = Arg(bundle, "appVer") ?? String.Empty;
            value.GfeVersion = Arg(bundle, "gfeVer") ?? String.Empty;
            value.RtspUrl = Arg(bundle, "rtspUrl");
            value.VideoCodec = Arg(bundle, "videoCodec");
            value.AudioConfig = Arg(bundle, "audioConfig");

            if (!TryBool(Arg(bundle, "audioEnabled"), out value.AudioEnabled))
                invalidField = "audioEnabled";
            else if (String.IsNullOrEmpty(value.Host)) invalidField = "host";
            else if (!IsHexKey(value.Rikey)) invalidField = "rikey";
            else if (String.IsNullOrEmpty(value.RtspUrl)) invalidField = "rtspUrl";
            else if (String.IsNullOrEmpty(value.VideoCodec)) invalidField = "videoCodec";
            else if (String.IsNullOrEmpty(value.AudioConfig)) invalidField = "audioConfig";
            else if (!TryInt(Arg(bundle, "w"), out value.Width)) invalidField = "w";
            else if (!TryInt(Arg(bundle, "h"), out value.Height)) invalidField = "h";
            else if (!TryInt(Arg(bundle, "fps"), out value.Fps)) invalidField = "fps";
            else if (!TryInt(Arg(bundle, "bitrate"), out value.Bitrate)) invalidField = "bitrate";
            else if (!TryInt(Arg(bundle, "rikeyid"), out value.RikeyId)) invalidField = "rikeyid";
            else if (!TryInt(Arg(bundle, "codecMode"), out value.CodecMode)) invalidField = "codecMode";
            else if (!TryBool(Arg(bundle, "hdr"), out value.Hdr)) invalidField = "hdr";
            else if (!TryBool(Arg(bundle, "fullRange"), out value.FullRange)) invalidField = "fullRange";
            else if (!TryBool(Arg(bundle, "opticalOutputEnabled"), out value.OpticalOutputEnabled))
                invalidField = "opticalOutputEnabled";
            else if (!TryBool(Arg(bundle, "performanceStats"), out value.PerformanceStats))
                invalidField = "performanceStats";
            else if (!TryBool(Arg(bundle, "gameMode"), out value.GameMode))
                invalidField = "gameMode";
            else if (value.Width <= 0) invalidField = "w";
            else if (value.Height <= 0) invalidField = "h";
            else if (value.Fps <= 0) invalidField = "fps";
            else if (value.Bitrate <= 0) invalidField = "bitrate";
            else if (value.CodecMode < 0) invalidField = "codecMode";
            else if (value.VideoCodec != "H264" && value.VideoCodec != "HEVC" &&
                     value.VideoCodec != "AV1") invalidField = "videoCodec";
            else if (value.AudioConfig != "Stereo" && value.AudioConfig != "51Surround" &&
                     value.AudioConfig != "71Surround") invalidField = "audioConfig";

            if (invalidField == null)
            {
                string playbackMode = Arg(bundle, "audioPlaybackMode");
                if (String.IsNullOrEmpty(playbackMode) || playbackMode == "WMP_DIRECT")
                    value.AudioPlaybackMode = 0;
                else if (playbackMode == "WMP_MOONLIGHT_PCM")
                    value.AudioPlaybackMode = 1;
                else if (playbackMode == "DISABLED")
                {
                    value.AudioPlaybackMode = 2;
                    value.AudioEnabled = 0;
                }
                else
                {
                    // Older clients may still send an EMSS-specific selector value.
                    // WMP has no matching EMSS mode; preserve backward compatibility
                    // by treating it as direct ESPlusPlayer delivery.
                    value.AudioPlaybackMode = 0;
                }
            }

            // Optional for clients predating native audio-sync diagnostics.
            if (!TryBool(Arg(bundle, "audioSyncEnabled"), out value.AudioSyncEnabled))
                value.AudioSyncEnabled = 0;

            // Optional for older Web clients; default off when no saved preference is supplied.
            if (!TryBool(Arg(bundle, "framePacing"), out value.FramePacing))
                value.FramePacing = 0;

            if (!TryBool(Arg(bundle, "disableWarnings"), out value.DisableWarnings))
                value.DisableWarnings = 0;

            if (!TryBool(Arg(bundle, "debugMode"), out value.DebugMode))
                value.DebugMode = 0; // Optional: older Web clients do not send this field.
            if (!TryBool(Arg(bundle, "deferExitUntilReleased"), out value.DeferExitUntilReleased))
                value.DeferExitUntilReleased = 0; // Optional: older Web clients retain automatic exit.
            if (invalidField != null) return false;
            request = value;
            return true;
        }

        private static string JsonQuote(string value)
        {
            if (value == null) return "null";
            return "\"" + value.Replace("\\", "\\\\")
                .Replace("\"", "\\\"")
                .Replace("\r", "\\r")
                .Replace("\n", "\n") + "\"";
        }

        private static void Send(Bundle message, string appId, string remotePort)
        {
            if (_port == null || String.IsNullOrEmpty(appId) ||
                String.IsNullOrEmpty(remotePort)) return;
            try { _port.Send(message, appId, remotePort, true); }
            catch (Exception ex) { Log.Error("trusted MessagePort send failed: " + ex.Message); }
        }

        private static void Respond(string appId, string remotePort, string id,
                                     string status, string payload)
        {
            var message = new Bundle();
            message.AddItem("protocol", Protocol);
            message.AddItem("id", id ?? String.Empty);
            message.AddItem("type", "response");
            message.AddItem("status", status ?? "error");
            message.AddItem("payload", payload ?? "{}");
            Send(message, appId, remotePort);
        }

        private static void Event(string appId, string remotePort, string name, string detail)
        {
            var message = new Bundle();
            message.AddItem("protocol", Protocol);
            message.AddItem("type", "event");
            message.AddItem("event", name);
            if (!String.IsNullOrEmpty(detail)) message.AddItem("detail", detail);
            Send(message, appId, remotePort);
        }

        // Native MLT_TRACE lines are copied into a bounded in-memory ring.
        // No file I/O or MessagePort send occurs on the native callback thread.
        internal static void NativeLogLine(IntPtr line)
        {
            try
            {
                if (line == IntPtr.Zero) return;
                string value = Marshal.PtrToStringAnsi(line);
                bool trace = value != null &&
                    value.IndexOf("video stream registration status=", StringComparison.Ordinal) >= 0;
                if (trace)
                    RecordNativeDiagnosticMarker("HostProtocol.NativeLogLine ENTER; next operation acquires Gate");
                RecordNativeDiagnostic(value);
                if (trace)
                    RecordNativeDiagnosticMarker("HostProtocol.NativeLogLine RETURN; target log enqueued");
            }
            catch (Exception ex)
            {
                // Never allow managed exceptions to cross the native callback ABI.
                Log.Error("WMP native log callback failed: " + ex.Message);
            }
        }

        // Called by ml_diag_cb. This path never acquires HostProtocol.Gate and
        // never performs MessagePort I/O on the native thread.
        internal static void NativeDiagnosticMarkerLine(IntPtr line)
        {
            try
            {
                if (line == IntPtr.Zero) return;
                RecordNativeDiagnosticMarker(Marshal.PtrToStringAnsi(line));
            }
            catch (Exception ex)
            {
                // Never allow managed exceptions to cross the native callback ABI.
                Log.Error("WMP native diagnostic marker callback failed: " + ex.Message);
            }
        }

        private static void RecordNativeDiagnosticMarker(string value)
        {
            if (String.IsNullOrEmpty(value)) return;
            if (value.Length > NativeDiagnosticLogLineLimit)
                value = value.Substring(0, NativeDiagnosticLogLineLimit) + " [truncated]";
            lock (NativeDiagnosticMarkerGate)
            {
                while (NativeDiagnosticMarkerLogs.Count >= NativeDiagnosticMarkerCapacity)
                {
                    NativeDiagnosticMarkerLogs.Dequeue();
                    _nativeDiagnosticMarkerDroppedCount++;
                }
                NativeDiagnosticMarkerLogs.Enqueue(DateTime.UtcNow.ToString("HH:mm:ss.fff",
                    CultureInfo.InvariantCulture) + " " + value);
                _nativeDiagnosticMarkerSequence++;
            }
            ScheduleDiagnosticDispatch();
        }

        private static void RecordDiagnostic(string value)
        {
            if (String.IsNullOrEmpty(value)) return;
            if (value.Length > DiagnosticLogLineLimit)
                value = value.Substring(0, DiagnosticLogLineLimit) + " [truncated]";
            lock (Gate)
            {
                while (DiagnosticLogs.Count >= DiagnosticLogCapacity)
                    DiagnosticLogs.Dequeue();
                DiagnosticLogs.Enqueue(DateTime.UtcNow.ToString("HH:mm:ss.fff",
                    CultureInfo.InvariantCulture) + " " + value);
                _diagnosticLogSequence++;
            }
            ScheduleDiagnosticDispatch();
        }

        private static void RecordNativeDiagnostic(string value)
        {
            if (String.IsNullOrEmpty(value)) return;
            if (value.Length > NativeDiagnosticLogLineLimit)
                value = value.Substring(0, NativeDiagnosticLogLineLimit) + " [truncated]";
            bool trace = value.IndexOf("video stream registration status=", StringComparison.Ordinal) >= 0;
            long sequence;
            lock (Gate)
            {
                while (NativeDiagnosticLogs.Count >= NativeDiagnosticLogCapacity)
                {
                    NativeDiagnosticLogs.Dequeue();
                    _nativeDiagnosticLogDroppedCount++;
                }
                NativeDiagnosticLogs.Enqueue(DateTime.UtcNow.ToString("HH:mm:ss.fff",
                    CultureInfo.InvariantCulture) + " " + value);
                sequence = ++_nativeDiagnosticLogSequence;
            }
            ScheduleDiagnosticDispatch();
        }

        private static void ScheduleDiagnosticDispatch()
        {
            string appId = _activeSessionAppId;
            string remotePort = _activeSessionRemotePort;
            if (String.IsNullOrEmpty(appId) || String.IsNullOrEmpty(remotePort)) return;
            if (Interlocked.Exchange(ref _diagnosticDispatchScheduled, 1) != 0) return;

            if (!ThreadPool.QueueUserWorkItem(delegate(object state)
            {
                try
                {
                    string targetAppId = _activeSessionAppId;
                    string targetRemotePort = _activeSessionRemotePort;
                    if (!String.IsNullOrEmpty(targetAppId) &&
                        !String.IsNullOrEmpty(targetRemotePort))
                        SendNewNativeDiagnosticLogs(targetAppId, targetRemotePort);
                }
                catch (Exception ex)
                {
                    Log.Error("WMP_DIAGNOSTICS asynchronous dispatch failed: " + ex);
                }
                finally
                {
                    Interlocked.Exchange(ref _diagnosticDispatchScheduled, 0);
                    // Close the enqueue-vs-dispatch race: if another callback
                    // appended a line while this worker was sending, schedule
                    // one more pass instead of waiting for the periodic fallback.
                    if (HasPendingDiagnosticDispatch())
                        ScheduleDiagnosticDispatch();
                }
            }))
            {
                Interlocked.Exchange(ref _diagnosticDispatchScheduled, 0);
                Log.Error("WMP_DIAGNOSTICS could not schedule asynchronous dispatch");
            }
        }

        private static bool HasPendingDiagnosticDispatch()
        {
            lock (Gate)
            {
                if (_nativeDiagnosticLogSentSequence < _nativeDiagnosticLogSequence ||
                    _diagnosticLogSentSequence < _diagnosticLogSequence)
                    return true;
            }
            lock (NativeDiagnosticMarkerGate)
            {
                return _nativeDiagnosticMarkerSentSequence < _nativeDiagnosticMarkerSequence;
            }
        }

        // Periodic worker snapshots have no request to acknowledge.
        private static void SendNewNativeDiagnosticLogs(string appId, string remotePort)
        {
            SendNewNativeDiagnosticLogs(appId, remotePort, null);
        }

        // Snapshot bounded diagnostic queues and send their new entries over the
        // trusted reply port. Native callbacks never call this method directly;
        // they only schedule the ThreadPool dispatcher after enqueueing a line.
        private static void SendNewNativeDiagnosticLogs(string appId, string remotePort, string id)
        {
            lock (DiagnosticDispatchGate)
            {
                SendNewNativeDiagnosticLogsLocked(appId, remotePort, id);
            }
        }

        private static void SendNewNativeDiagnosticLogsLocked(string appId, string remotePort, string id)
        {
            string[] snapshot = new string[0];
            string[] hostSnapshot = new string[0];
            int start = 0;
            int hostStart = 0;
            long sequence = -1;
            long dropped = -1;
            long hostSequence = -1;
            bool gateBusy = !Monitor.TryEnter(Gate);
            if (!gateBusy)
            {
                try
                {
                    snapshot = NativeDiagnosticLogs.ToArray();
                    long oldestSequence = _nativeDiagnosticLogSequence - snapshot.Length + 1;
                    long firstSequence = Math.Max(_nativeDiagnosticLogSentSequence + 1, oldestSequence);
                    start = (int)Math.Max(0, firstSequence - oldestSequence);
                    _nativeDiagnosticLogSentSequence = _nativeDiagnosticLogSequence;
                    sequence = _nativeDiagnosticLogSequence;
                    dropped = _nativeDiagnosticLogDroppedCount;

                    hostSnapshot = DiagnosticLogs.ToArray();
                    long oldestHostSequence = _diagnosticLogSequence - hostSnapshot.Length + 1;
                    long firstHostSequence = Math.Max(_diagnosticLogSentSequence + 1, oldestHostSequence);
                    hostStart = (int)Math.Max(0, firstHostSequence - oldestHostSequence);
                    _diagnosticLogSentSequence = _diagnosticLogSequence;
                    hostSequence = _diagnosticLogSequence;
                }
                finally { Monitor.Exit(Gate); }
            }

            string[] markerSnapshot;
            int markerStart;
            long markerSequence, markerDropped;
            lock (NativeDiagnosticMarkerGate)
            {
                markerSnapshot = NativeDiagnosticMarkerLogs.ToArray();
                long oldestMarkerSequence = _nativeDiagnosticMarkerSequence - markerSnapshot.Length + 1;
                long firstMarkerSequence = Math.Max(_nativeDiagnosticMarkerSentSequence + 1, oldestMarkerSequence);
                markerStart = (int)Math.Max(0, firstMarkerSequence - oldestMarkerSequence);
                _nativeDiagnosticMarkerSentSequence = _nativeDiagnosticMarkerSequence;
                markerSequence = _nativeDiagnosticMarkerSequence;
                markerDropped = _nativeDiagnosticMarkerDroppedCount;
            }

            // Persist each newly drained slice before advancing beyond the current
            // dispatch. This runs on the managed worker, not on native callbacks.
            if (!gateBusy)
            {
                PersistDiagnosticLines("NATIVE", snapshot, start);
                PersistDiagnosticLines("HOST", hostSnapshot, hostStart);
            }
            PersistDiagnosticLines("ESPLUS", markerSnapshot, markerStart);

            // A request is acknowledged before forwarding the event burst. The
            // same routine is also called asynchronously whenever a log is queued.
            if (!String.IsNullOrEmpty(id))
            {
                Respond(appId, remotePort, id, "ok",
                    "{\"sent\":" + (gateBusy ? 0 : snapshot.Length - start).ToString(CultureInfo.InvariantCulture) +
                ",\"sequence\":" + sequence.ToString(CultureInfo.InvariantCulture) +
                ",\"buffered\":" + snapshot.Length.ToString(CultureInfo.InvariantCulture) +
                ",\"dropped\":" + dropped.ToString(CultureInfo.InvariantCulture) +
                ",\"gateBusy\":" + (gateBusy ? "true" : "false") +
                ",\"hostSent\":" + (gateBusy ? 0 : hostSnapshot.Length - hostStart).ToString(CultureInfo.InvariantCulture) +
                ",\"hostSequence\":" + hostSequence.ToString(CultureInfo.InvariantCulture) +
                ",\"hostBuffered\":" + hostSnapshot.Length.ToString(CultureInfo.InvariantCulture) +
                ",\"markerSent\":" + (markerSnapshot.Length - markerStart).ToString(CultureInfo.InvariantCulture) +
                ",\"markerSequence\":" + markerSequence.ToString(CultureInfo.InvariantCulture) +
                ",\"markerBuffered\":" + markerSnapshot.Length.ToString(CultureInfo.InvariantCulture) +
                ",\"markerDropped\":" + markerDropped.ToString(CultureInfo.InvariantCulture) + "}");
            }

            for (int i = markerStart; i < markerSnapshot.Length; i++)
                Event(appId, remotePort, "wmpNativeDiag", markerSnapshot[i]);
            if (!gateBusy)
            {
                for (int i = start; i < snapshot.Length; i++)
                    Event(appId, remotePort, "wmpNativeLog", snapshot[i]);
                for (int i = hostStart; i < hostSnapshot.Length; i++)
                    Event(appId, remotePort, "wmpHostDiagnostic", hostSnapshot[i]);
            }
        }

        internal static void NativeStageStarting(int stage, string name)
        {
            try
            {
                if (String.IsNullOrEmpty(name)) return;
                lock (Gate)
                {
                    if (!_workerActive || _stopRequested ||
                        String.IsNullOrEmpty(_stageAppId) || String.IsNullOrEmpty(_stageRemotePort))
                        return;

                    StageMessages.Enqueue("ProgressMsg: Starting " + name + "...");
                    if (!_stageDispatchScheduled)
                    {
                        _stageDispatchScheduled = true;
                        if (!ThreadPool.QueueUserWorkItem(DrainStageMessages))
                            _stageDispatchScheduled = false;
                    }
                }
            }
            catch (Exception ex)
            {
                // Never allow a managed exception to cross the native callback ABI.
                Log.Error("WMP stage callback failed: " + ex.Message);
            }
        }

        // Common C callbacks may run on packet-processing threads. Queue the
        // shared EMSS message strings and send them from a managed worker instead.
        internal static void NativeConnectionStatusUpdate(int status)
        {
            try
            {
                string message = status == 0
                    ? "NoWarningMsg: Connection to PC has been improved."
                    : status == 1
                        ? "WarningMsg: Slow connection to PC.\nReduce your bitrate!"
                        : null;
                if (message == null) return;

                lock (Gate)
                {
                    if (!_workerActive || _stopRequested ||
                        String.IsNullOrEmpty(_stageAppId) || String.IsNullOrEmpty(_stageRemotePort))
                        return;

                    ConnectionStatusMessages.Enqueue(message);
                    if (!_connectionStatusDispatchScheduled)
                    {
                        _connectionStatusDispatchScheduled = true;
                        if (!ThreadPool.QueueUserWorkItem(DrainConnectionStatusMessages))
                            _connectionStatusDispatchScheduled = false;
                    }
                }
            }
            catch (Exception ex)
            {
                // Never allow managed exceptions to cross the native callback ABI.
                Log.Error("WMP connection-status callback failed: " + ex.Message);
            }
        }

        private static void DrainConnectionStatusMessages(object state)
        {
            while (true)
            {
                string message;
                string appId;
                string remotePort;
                lock (Gate)
                {
                    if (ConnectionStatusMessages.Count == 0)
                    {
                        _connectionStatusDispatchScheduled = false;
                        return;
                    }
                    message = ConnectionStatusMessages.Dequeue();
                    appId = _stageAppId;
                    remotePort = _stageRemotePort;
                }
                if (!String.IsNullOrEmpty(appId) && !String.IsNullOrEmpty(remotePort))
                    Event(appId, remotePort, message, null);
            }
        }

        private static void DrainStageMessages(object state)
        {
            while (true)
            {
                string message;
                string appId;
                string remotePort;
                lock (Gate)
                {
                    if (StageMessages.Count == 0)
                    {
                        _stageDispatchScheduled = false;
                        return;
                    }
                    message = StageMessages.Dequeue();
                    appId = _stageAppId;
                    remotePort = _stageRemotePort;
                }
                if (!String.IsNullOrEmpty(appId) && !String.IsNullOrEmpty(remotePort))
                    Event(appId, remotePort, message, null);
            }
        }

        private static void OnMessage(object sender, MessageReceivedEventArgs e)
        {
            try
            {
                if (e == null || e.Remote == null ||
                    e.Remote.Trusted != true || e.Remote.AppId != WebAppId)
                {
                    Log.Error("rejected untrusted or unexpected WMP MessagePort sender");
                    return;
                }

                Bundle bundle = e.Message;
                string appId = e.Remote.AppId;
                string remotePort = e.Remote.PortName;
                string protocol = Item(bundle, "protocol");
                string id = Item(bundle, "id");
                string command = Item(bundle, "command");
                string payload = Item(bundle, "payload");

                if (protocol != Protocol)
                {
                    Respond(appId, remotePort, id, "error",
                        "{\"error\":\"unsupported_protocol\"}");
                    return;
                }
                if (String.IsNullOrEmpty(command))
                {
                    Respond(appId, remotePort, id, "error",
                        "{\"error\":\"invalid_request\"}");
                    return;
                }
                bool inputCommand = command == "input_key" ||
                    command == "mouse_move" || command == "mouse_button" ||
                    command == "mouse_scroll" || command == "gamepad_arrival" ||
                    command == "gamepad_state";
                if (String.IsNullOrEmpty(id) && !inputCommand)
                {
                    Respond(appId, remotePort, id, "error",
                        "{\"error\":\"invalid_request\"}");
                    return;
                }
                if (payload != null && payload.Length > 2048)
                {
                    Respond(appId, remotePort, id, "error",
                        "{\"error\":\"payload_too_large\"}");
                    return;
                }

                if (command == "start_session" || command == "stop_session")
                    {
                        Log.Info("WMP_LIFECYCLE command_received command=" + command +
                            " requestId=" + (id ?? "<missing>") +
                            " sender=" + appId + " remotePort=" + remotePort);
                    }

                switch (command)
                {
                    case "input_key":
                    case "mouse_move":
                    case "mouse_button":
                    case "mouse_scroll":
                    case "gamepad_arrival":
                    case "gamepad_state":
                        HandleInputCommand(command, bundle);
                        return;
                    case "ping":
                        Respond(appId, remotePort, id, "ok",
                            "{\"pong\":true,\"service\":" +
                            JsonQuote(_ready ? "ready" : "initializing") + "}");
                        return;
                    case "get_status":
                    case "probe_esplus":
                        SendStatus(appId, remotePort, id);
                        return;
                    case "get_logs":
                        // Historical replay is forbidden: every diagnostic entry is
                        // delivered only through the shared incremental sent cursors.
                        SendNewNativeDiagnosticLogs(appId, remotePort, id);
                        return;
                    case "get_new_logs":
                        // Acknowledge before forwarding log events: a large event burst
                        // must not hold the request response behind MessagePort sends.
                        SendNewNativeDiagnosticLogs(appId, remotePort, id);
                        return;
                    case "toggle_stats":
                        ToggleStats(appId, remotePort, id);
                        return;
                    case "make_cert":
                    case "http_init":
                    case "open_url":
                    case "pair":
                    case "cancel_request":
                        HandleNativeHttpCommand(command, bundle, appId, remotePort, id);
                        return;
                    case "start_session":
                        StartSession(bundle, appId, remotePort, id);
                        return;
                    case "stop_session":
                        StopSession(appId, remotePort, id);
                        return;
                    case "release_session":
                        ReleaseSession(appId, remotePort, id);
                        return;
                    default:
                        Respond(appId, remotePort, id, "error",
                            "{\"error\":\"unsupported_command\"}");
                        return;
                }
            }
            catch (Exception ex)
            {
                Log.Error("WMP MessagePort request failed: " + ex);
            }
        }

        private static void HandleNativeHttpCommand(
            string command, Bundle bundle, string appId, string remotePort, string id)
        {
            EngineApi engine = _engine;
            if (engine == null)
            {
                Respond(appId, remotePort, id, "error", "{\"error\":\"native_engine_unavailable\"}");
                return;
            }

            // Cancellation must not wait for the serialization gate: it is specifically
            // intended to interrupt an in-flight native HTTP request.
            if (command == "cancel_request")
            {
                try
                {
                    engine.CancelRequest();
                    Respond(appId, remotePort, id, "ok", "{\"cancelled\":true}");
                }
                catch (Exception ex)
                {
                    Log.Error("WMP native HTTP cancellation failed: " + ex);
                    Respond(appId, remotePort, id, "error", "{\"error\":\"native_call_failed\"}");
                }
                return;
            }

            // Copy MessagePort arguments before leaving the callback: the worker
            // must not depend on the lifetime of the received Bundle.
            string certPemArg = Arg(bundle, "certPem");
            string keyPemArg = Arg(bundle, "keyPem");
            string uniqueIdArg = Arg(bundle, "uniqueId");
            string urlArg = Arg(bundle, "url");
            string ppkArg = Arg(bundle, "ppk");
            string addressArg = Arg(bundle, "address");
            string pinArg = Arg(bundle, "pin");
            int serverMajorArg = 0, httpPortArg = 0;
            bool pairNumbersValid = TryInt(Arg(bundle, "serverMajor"), out serverMajorArg) &&
                TryInt(Arg(bundle, "httpPort"), out httpPortArg);

            // Native HTTP calls may block on network I/O. Never run them on the
            // MessagePort callback thread or on the session lifecycle worker.
            // Track queued as well as running operations so release_session cannot
            // overtake a request that has not acquired NativeHttpGate yet.
            BeginNativeHttpOperation();
            ThreadPool.QueueUserWorkItem(delegate
            {
                try
                {
                    lock (NativeHttpGate)
                    {
                        if (command == "make_cert")
                        {
                            IntPtr certPointer = IntPtr.Zero;
                            IntPtr keyPointer = IntPtr.Zero;
                            try
                            {
                                int code = engine.MakeCert(out certPointer, out keyPointer);
                                if (code != 0 || certPointer == IntPtr.Zero || keyPointer == IntPtr.Zero)
                                {
                                    Respond(appId, remotePort, id, "error",
                                        "{\"error\":\"make_cert_failed\",\"code\":" +
                                        code.ToString(CultureInfo.InvariantCulture) + "}");
                                    return;
                                }
                                string cert = Marshal.PtrToStringAnsi(certPointer);
                                string key = Marshal.PtrToStringAnsi(keyPointer);
                                Respond(appId, remotePort, id, "ok",
                                    "{\"certPem\":" + JsonQuote(cert) +
                                    ",\"keyPem\":" + JsonQuote(key) + "}");
                            }
                            finally
                            {
                                if (certPointer != IntPtr.Zero) engine.Free(certPointer);
                                if (keyPointer != IntPtr.Zero) engine.Free(keyPointer);
                            }
                            return;
                        }

                        if (command == "http_init")
                        {
                            string cert = certPemArg;
                            string key = keyPemArg;
                            string uniqueId = uniqueIdArg;
                            if (String.IsNullOrEmpty(cert) || String.IsNullOrEmpty(key) ||
                                String.IsNullOrEmpty(uniqueId) || cert.Length > 32768 ||
                                key.Length > 32768 || uniqueId.Length > 128)
                            {
                                Respond(appId, remotePort, id, "error",
                                    "{\"error\":\"invalid_request\"}");
                                return;
                            }
                            int code = engine.HttpInit(cert, key, uniqueId);
                            Respond(appId, remotePort, id, code == 0 ? "ok" : "error",
                                "{\"code\":" + code.ToString(CultureInfo.InvariantCulture) +
                                (code == 0 ? "}" : ",\"error\":\"http_init_failed\"}"));
                            return;
                        }

                        if (command == "open_url")
                        {
                            string url = urlArg;
                            string ppk = ppkArg;
                            if (String.IsNullOrEmpty(url) || url.Length > 32768 ||
                                (ppk != null && ppk.Length > 32768))
                            {
                                Respond(appId, remotePort, id, "error",
                                    "{\"error\":\"invalid_request\"}");
                                return;
                            }
                            IntPtr output = IntPtr.Zero;
                            int outputLength = 0;
                            try
                            {
                                int code = engine.OpenUrl(url, ppk, out output, out outputLength);
                                if (code != 0)
                                {
                                    Respond(appId, remotePort, id, "error",
                                        "{\"error\":\"open_url_failed\",\"code\":" +
                                        code.ToString(CultureInfo.InvariantCulture) + "}");
                                    return;
                                }
                                if (outputLength < 0 || outputLength > 4 * 1024 * 1024 ||
                                    (outputLength > 0 && output == IntPtr.Zero))
                                {
                                    Respond(appId, remotePort, id, "error",
                                        "{\"error\":\"invalid_native_response\"}");
                                    return;
                                }
                                byte[] bytes = new byte[outputLength];
                                if (outputLength > 0) Marshal.Copy(output, bytes, 0, outputLength);
                                string encoded = Convert.ToBase64String(bytes);
                                Respond(appId, remotePort, id, "ok",
                                    "{\"dataBase64\":" + JsonQuote(encoded) +
                                    ",\"length\":" + outputLength.ToString(CultureInfo.InvariantCulture) + "}");
                            }
                            finally
                            {
                                if (output != IntPtr.Zero) engine.Free(output);
                            }
                            return;
                        }

                        if (command == "pair")
                        {
                            int serverMajor = serverMajorArg;
                            int httpPort = httpPortArg;
                            string address = addressArg;
                            string pin = pinArg;
                            if (!pairNumbersValid || serverMajor <= 0 ||
                                httpPort <= 0 || httpPort > 65535 ||
                                String.IsNullOrEmpty(address) || address.Length > 1024 ||
                                String.IsNullOrEmpty(pin) || pin.Length > 128)
                            {
                                Respond(appId, remotePort, id, "error",
                                    "{\"error\":\"invalid_request\"}");
                                return;
                            }
                            IntPtr certPointer = IntPtr.Zero;
                            try
                            {
                                int code = engine.Pair(serverMajor, address, httpPort, pin,
                                    out certPointer);
                                if (code != 0)
                                {
                                    Respond(appId, remotePort, id, "error",
                                        "{\"error\":\"pair_failed\",\"code\":" +
                                        code.ToString(CultureInfo.InvariantCulture) + "}");
                                    return;
                                }
                                string cert = certPointer == IntPtr.Zero
                                    ? String.Empty : Marshal.PtrToStringAnsi(certPointer);
                                Respond(appId, remotePort, id, "ok",
                                    "{\"serverCertPem\":" + JsonQuote(cert) + "}");
                            }
                            finally
                            {
                                if (certPointer != IntPtr.Zero) engine.Free(certPointer);
                            }
                        }
                    }
                }
                catch (Exception ex)
                {
                    Log.Error("WMP native HTTP command failed command=" + command + ": " + ex);
                    Respond(appId, remotePort, id, "error",
                        "{\"error\":\"native_call_failed\"}");
                }
                finally
                {
                    EndNativeHttpOperation();
                }
            });
        }

        private static void ToggleStats(string appId, string remotePort, string id)
        {
            bool enabled;
            lock (StatsToggleGate)
            {
                lock (Gate) enabled = !_statsEnabled;

                if (enabled)
                {
                    // Keep the worker out until the enabled state and its initial
                    // notification have been published in order.
                    lock (StatsCollectionGate)
                    {
                        lock (Gate)
                        {
                            _statsEnabled = true;
                            _statsSnapshotPending = true;
                            StatsStateChanged.Set();
                            if (_engine != null) _engine.SetPerformanceStatsEnabled(1);

                            Event(appId, remotePort, "StatsStateMsg: 1", null);
                        }
                    }
                }
                else
                {
                    // Publish the disabled flag immediately. The sampling loop and
                    // every event sender check it before doing further overlay work.
                    lock (Gate)
                    {
                        _statsEnabled = false;
                        _statsSnapshotPending = false;
                        StatsStateChanged.Set();
                    }
                    if (_engine != null) _engine.SetPerformanceStatsEnabled(0);

                    // Drain any sampling pass that was already in progress before
                    // publishing the hide transition to the WebApp.
                    lock (StatsCollectionGate)
                    {
                        lock (Gate)
                        {
                            Event(appId, remotePort, "StatsStateMsg: 0", null);
                            Event(appId, remotePort, "NoStatMsg: ", null);
                        }
                    }
                }
            }
            Respond(appId, remotePort, id, "ok",
                "{\"enabled\":" + (enabled ? "true" : "false") + "}");
        }

        private static bool SendStatsEventIfEnabled(string appId, string remotePort,
                                                    string eventName, string detail)
        {
            lock (Gate)
            {
                if (!_statsEnabled) return false;
                Event(appId, remotePort, eventName, detail);
                return true;
            }
        }

        private static bool SendStatsUpdateIfEnabled(string appId, string remotePort, string detail)
        {
            lock (Gate)
            {
                if (!_statsEnabled) return false;
                Event(appId, remotePort, "StatMsg: " + detail, null);
                return true;
            }
        }

        private static void SendStatsSnapshotCompleteIfEnabled(string appId, string remotePort,
                                                                    bool hasStatisticsValues)
        {
            lock (Gate)
            {
                if (!_statsEnabled || !_statsSnapshotPending) return;
                Event(appId, remotePort, "StatsSnapshotMsg: " + (hasStatisticsValues ? "1" : "0"), null);
                _statsSnapshotPending = false;
            }
        }

        private static string FormatSessionInfo(StartRequest request, EngineApi.StreamInfo stream,
                                                int requestedAudioQuality, int hostReportedAudioQuality)
        {
            var text = new System.Text.StringBuilder(256);
            uint width = stream.VideoWidth != 0 ? stream.VideoWidth : (uint)request.Width;
            uint height = stream.VideoHeight != 0 ? stream.VideoHeight : (uint)request.Height;
            string codec;
            if ((stream.VideoFormat & 0x000Fu) != 0)
            {
                codec = "H.264";
                if (stream.H264LevelIdc != 0)
                    codec += " L" + (stream.H264LevelIdc / 10).ToString(CultureInfo.InvariantCulture) + "." +
                        (stream.H264LevelIdc % 10).ToString(CultureInfo.InvariantCulture);
            }
            else if ((stream.VideoFormat & 0x0F00u) != 0 ||
                     String.Equals(request.VideoCodec, "HEVC", StringComparison.Ordinal))
                codec = stream.VideoHdrActive != 0
                    ? "HEVC 10-bit HDR"
                    : ((stream.VideoFormat & 0xAA00u) != 0 ? "HEVC 10-bit SDR" : "HEVC");
            else if ((stream.VideoFormat & 0xF000u) != 0)
                codec = (stream.VideoFormat & 0xAA00u) != 0
                    ? "AV1 10-bit SDR" : "AV1";
            else
                codec = String.IsNullOrEmpty(request.VideoCodec) ? "UNKNOWN" : request.VideoCodec;

            text.Append("Video stream: ").Append(width.ToString(CultureInfo.InvariantCulture)).Append('x')
                .Append(height.ToString(CultureInfo.InvariantCulture)).Append(" (Codec: ")
                .Append(codec).Append(")\n");

            if (request.AudioEnabled == 0 || stream.AudioCodec == 0)
            {
                text.Append("Audio stream: -\n");
                return text.ToString();
            }

            // StreamInfo.AudioCodec mirrors the codec registered with ESPlusPlayer:
            // 1=OPUS, 2=AC-3, 3/5=E-AC-3, 4/6/7=PCM.
            string audioCodec = stream.AudioCodec == 3 || stream.AudioCodec == 5 ? "E-AC-3" :
                stream.AudioCodec == 2 ? "AC-3" :
                stream.AudioCodec == 1 ? "OPUS" :
                stream.AudioCodec == 4 || stream.AudioCodec == 6 || stream.AudioCodec == 7 ? "PCM" : "UNKNOWN";
            // The codec label above comes from the output format registered with ESPlusPlayer.
            // Keep the decoding mode separate: a direct route may still register E-AC-3
            // after software Opus transcoding, while a software decoder registers PCM.
            bool audioWasSoftwareProcessed =
                stream.AudioCodec == 4 || stream.AudioCodec == 5 ||
                stream.AudioCodec == 6 || stream.AudioCodec == 7;
            string audioMode = audioWasSoftwareProcessed ||
                request.AudioPlaybackMode == 1 ? "[Software]" : "[Hardware]";
            string layout = stream.AudioChannels == 2 ? "Stereo" :
                stream.AudioChannels == 6 ? "5.1" :
                stream.AudioChannels == 8 ? "7.1" : "-";
            string audioQualityMarker = requestedAudioQuality == 1
                ? (hostReportedAudioQuality == 1 ? "|HQG" :
                   (hostReportedAudioQuality < 0 ? "|HQ" : String.Empty))
                : String.Empty;
            text.Append("Audio stream: ").Append(audioCodec).Append(audioQualityMarker)
                .Append(' ').Append(audioMode).Append(" (").Append(layout)
                .Append(", ").Append(stream.AudioChannels.ToString(CultureInfo.InvariantCulture))
                .Append(" channels)\n");

            string audioInputCodec = stream.AudioInputCodec == 1 ? "OPUS" :
                stream.AudioInputCodec == 2 ? "AC-3" :
                stream.AudioInputCodec == 3 ? "E-AC-3" : null;
            if (audioInputCodec != null && audioInputCodec != audioCodec)
                text.Append("Audio input: ").Append(audioInputCodec).Append("\n");
            return text.ToString();
        }

        private static string FormatStats(StartRequest request, EngineApi.StreamInfo stream,
                                          uint opusSoftwareDecodeAverageUs)
        {
            var text = new System.Text.StringBuilder(512);

            // Match EMSS: publish the video block only after received frames exist.
            if (stream.VideoFpsReceived > 0)
            {
                text.Append("Video FPS: ")
                    .Append(stream.VideoFpsTotal > 0
                        ? stream.VideoFpsTotal.ToString("0.00", CultureInfo.InvariantCulture)
                        : "-")
                    .Append("\n");

                if (request.AudioEnabled != 0 && stream.AudioCodec != 0)
                {
                    uint displayedAudioBitrate = stream.AudioCodec == 5
                        ? stream.AudioOutputBitrateKbps : stream.AudioBitrateKbps;
                    text.Append("Audio bitrate: ").Append(displayedAudioBitrate != 0
                        ? displayedAudioBitrate.ToString(CultureInfo.InvariantCulture) : "-")
                        .Append(" kbps\n");
                    if (stream.AudioCodec == 5)
                        text.Append("Audio input bitrate: ").Append(stream.AudioBitrateKbps != 0
                            ? stream.AudioBitrateKbps.ToString(CultureInfo.InvariantCulture) : "-")
                            .Append(" kbps\n");
                }

                if (stream.AudioCodec == 5)
                    text.Append("Audio transcode: ")
                        .Append((stream.AudioTranscodeLatencyUs / 1000.0).ToString("0.00", CultureInfo.InvariantCulture))
                        .Append(" ms avg\n");
                else if ((stream.AudioCodec == 6 || stream.AudioCodec == 7) && stream.AudioTranscodeLatencyUs > 0)
                    text.Append("Dolby decode: ")
                        .Append((stream.AudioTranscodeLatencyUs / 1000.0).ToString("0.00", CultureInfo.InvariantCulture))
                        .Append(" ms avg\n");
                else if (stream.AudioCodec == 4 && opusSoftwareDecodeAverageUs > 0)
                    text.Append("Audio delay: ")
                        .Append((opusSoftwareDecodeAverageUs / 1000.0).ToString("0.00", CultureInfo.InvariantCulture))
                        .Append(" ms\n");

                if (request.AudioEnabled == 0)
                    text.Append("Audio FEC: -\n");
                else
                    text.Append("Audio FEC: ")
                        .Append(stream.AudioFecRecovered.ToString(CultureInfo.InvariantCulture)).Append(" recovered · ")
                        .Append(stream.AudioFecFailed.ToString(CultureInfo.InvariantCulture)).Append(" failed · ")
                        .Append(stream.AudioFecOutOfOrder.ToString(CultureInfo.InvariantCulture)).Append(" out-of-order\n");

                text.Append("Frame rates: ")
                    .Append(stream.VideoFpsReceived.ToString("0.00", CultureInfo.InvariantCulture)).Append(" Recv | ")
                    .Append(stream.VideoFpsDecoded > 0
                        ? stream.VideoFpsDecoded.ToString("0.00", CultureInfo.InvariantCulture) : "-").Append(" Dec | ")
                    .Append(stream.VideoFpsRendered > 0
                        ? stream.VideoFpsRendered.ToString("0.00", CultureInfo.InvariantCulture) : "-").Append(" Accepted\n");

                text.Append("Incoming bitrate from network: ")
                    .Append(stream.VideoBitrateKbps > 0
                        ? (stream.VideoBitrateKbps / 1000.0).ToString("0.00", CultureInfo.InvariantCulture)
                        : "-")
                    .Append(stream.VideoBitrateKbps > 0 ? " Mbps\n" : "\n");
            }

            // EMSS publishes renderer/latency statistics only after a frame rendered.
            if (stream.VideoFpsRendered > 0)
            {
                text.Append("Frames missing from stream: ")
                    .Append((stream.NetworkDroppedPercentX100 / 100.0).ToString("0.00", CultureInfo.InvariantCulture))
                    .Append("%\n");

                text.Append("Average network latency: ");
                if (stream.NetworkRttMs != 0)
                    text.Append(stream.NetworkRttMs.ToString(CultureInfo.InvariantCulture)).Append(" ms (variance: ")
                        .Append(stream.NetworkVarianceMs.ToString(CultureInfo.InvariantCulture)).Append(" ms)\n");
                else
                    text.Append("N/A\n");

                text.Append("Average processing time: ")
                    .Append(stream.VideoFpsDecoded > 0
                        ? (stream.AverageDecodeUs / 1000.0).ToString("0.00", CultureInfo.InvariantCulture) + " ms"
                        : "-").Append("\n");
                text.Append("Average renderer submit time: ")
                    .Append((stream.AverageRenderUs / 1000.0).ToString("0.00", CultureInfo.InvariantCulture))
                    .Append(" ms\n");
            }

            return text.ToString();
        }

        private static void SendStatus(string appId, string remotePort, string id)
        {
            bool running = false;
            bool workerActive;
            lock (Gate) workerActive = _workerActive;
            int statsResult = -1;
            int lastErrorCode = 0;
            var stats = new EngineApi.Stats();
            stats.StructSize = Marshal.SizeOf(typeof(EngineApi.Stats));
            string lastErrorDiagnostic;
            try
            {
                if (_engine != null)
                {
                    running = _engine.Running() != 0;
                    statsResult = _engine.GetStats(ref stats);
                    lastErrorCode = _engine.ReadLastError(out lastErrorDiagnostic);
                }
            }
            catch (Exception ex)
            {
                Log.Error("WMP status snapshot failed: " + ex.Message);
            }

            string payload = "{\"service\":" + JsonQuote(_ready ? "ready" : "stopping") +
                ",\"engine\":" + JsonQuote(_engine != null ? "libmlengine" : "unavailable") +
                ",\"sessionState\":" + JsonQuote(running ? "running" : workerActive ? "connecting" : "idle") +
                ",\"running\":" + (running ? "true" : "false") +
                ",\"workerActive\":" + (workerActive ? "true" : "false") +
                ",\"playbackClockAvailable\":" + (_engine != null && _engine.EsplusPlaybackClockAvailable ? "true" : "false") +
                ",\"libraryLoaded\":" + (_engine != null ? "true" : "false") +
                ",\"esplus\":" + JsonQuote(_esplusState) +
                ",\"streamApi\":" + JsonQuote(_esplusFamily) +
                ",\"loadError\":" + JsonQuote(_loadError) +
                ",\"statsAvailable\":" + (statsResult == 0 ? "true" : "false") +
                ",\"submitted\":" + (statsResult == 0 ? stats.Submitted.ToString(CultureInfo.InvariantCulture) : "0") +
                ",\"fpsSubmitted\":" + (statsResult == 0 ? stats.FpsSubmitted.ToString(CultureInfo.InvariantCulture) : "0") +
                ",\"depthMs\":" + (statsResult != 0 || stats.DepthMs == Int32.MinValue
                    ? "null" : stats.DepthMs.ToString(CultureInfo.InvariantCulture)) +
                ",\"audioDepthMs\":" + (statsResult != 0 || stats.AudioDepthMs == Int32.MinValue
                    ? "null" : stats.AudioDepthMs.ToString(CultureInfo.InvariantCulture)) +
                ",\"playingMs\":" + (statsResult != 0 || stats.PlayingMs == UInt32.MaxValue
                    ? "null" : stats.PlayingMs.ToString(CultureInfo.InvariantCulture)) +
                ",\"playerErrors\":" + (statsResult == 0 ? stats.Errors.ToString(CultureInfo.InvariantCulture) : "0") +
                ",\"lastPlayerError\":" + (statsResult == 0 ? stats.LastError.ToString(CultureInfo.InvariantCulture) : "0") +
                ",\"videoQueueEmptyEvents\":" + (statsResult == 0 ? stats.Underruns.ToString(CultureInfo.InvariantCulture) : "0") +
                ",\"videoQueueFullEvents\":" + (statsResult == 0 ? stats.Overruns.ToString(CultureInfo.InvariantCulture) : "0") +
                ",\"underruns\":" + (statsResult == 0 ? stats.Underruns.ToString(CultureInfo.InvariantCulture) : "0") +
                ",\"overruns\":" + (statsResult == 0 ? stats.Overruns.ToString(CultureInfo.InvariantCulture) : "0") +
                ",\"lastErrorCode\":" + lastErrorCode.ToString(CultureInfo.InvariantCulture) + "}";
            Respond(appId, remotePort, id, "ok", payload);
        }

        private static string DiagnosticArgument(Bundle bundle, string name, bool sensitive)
        {
            string value = Arg(bundle, name);
            if (value == null) return "<missing>";
            if (sensitive) return "<redacted>";
            return value.Replace("\r", "\\r").Replace("\n", "\n");
        }

        private static void LogStartArguments(Bundle bundle)
        {
            int debugMode;
            if (!TryBool(Arg(bundle, "debugMode"), out debugMode) || debugMode == 0)
                return;

            // DEBUG_MODE diagnostics deliberately redact host addresses and session secrets.
            Log.Info("WMP start_session arguments (DEBUG_MODE): " +
                "host=" + DiagnosticArgument(bundle, "host", true) +
                ", w=" + DiagnosticArgument(bundle, "w", false) +
                ", h=" + DiagnosticArgument(bundle, "h", false) +
                ", fps=" + DiagnosticArgument(bundle, "fps", false) +
                ", bitrate=" + DiagnosticArgument(bundle, "bitrate", false) +
                ", rikey=" + DiagnosticArgument(bundle, "rikey", true) +
                ", rikeyid=" + DiagnosticArgument(bundle, "rikeyid", false) +
                ", appVer=" + DiagnosticArgument(bundle, "appVer", false) +
                ", gfeVer=" + DiagnosticArgument(bundle, "gfeVer", false) +
                ", rtspUrl=" + DiagnosticArgument(bundle, "rtspUrl", true) +
                ", videoCodec=" + DiagnosticArgument(bundle, "videoCodec", false) +
                ", audioConfig=" + DiagnosticArgument(bundle, "audioConfig", false) +
                ", audioEnabled=" + DiagnosticArgument(bundle, "audioEnabled", false) +
                ", codecMode=" + DiagnosticArgument(bundle, "codecMode", false) +
                ", hdr=" + DiagnosticArgument(bundle, "hdr", false) +
                ", fullRange=" + DiagnosticArgument(bundle, "fullRange", false) +
                ", gameMode=" + DiagnosticArgument(bundle, "gameMode", false) +
                ", opticalOutputEnabled=" + DiagnosticArgument(bundle, "opticalOutputEnabled", false) +
                ", audioPlaybackMode=" + DiagnosticArgument(bundle, "audioPlaybackMode", false) +
                ", debugMode=" + DiagnosticArgument(bundle, "debugMode", false) +
                ", deferExitUntilReleased=" + DiagnosticArgument(bundle, "deferExitUntilReleased", false));
        }

        private static void StartSession(Bundle bundle, string appId,
                                         string remotePort, string id)
        {
            Log.Info("WMP_LIFECYCLE start_session_validation_begin requestId=" + id);
            LogStartArguments(bundle);

            if (!_ready)
            {
                Log.Error("WMP_LIFECYCLE start_session_rejected reason=service_not_ready");
                Respond(appId, remotePort, id, "error",
                    "{\"error\":\"service_not_ready\"}");
                return;
            }
            if (_engine == null)
            {
                Log.Error("WMP_LIFECYCLE start_session_rejected reason=engine_unavailable detail=" + (_loadError ?? "<none>"));
                Respond(appId, remotePort, id, "error",
                    "{\"error\":\"engine_unavailable\",\"detail\":" + JsonQuote(_loadError) + "}");
                return;
            }
            if (_esplusState != "symbols_detected")
            {
                Log.Error("WMP_LIFECYCLE start_session_rejected reason=esplus_unavailable state=" + _esplusState);
                Respond(appId, remotePort, id, "error",
                    "{\"error\":\"esplus_unavailable\"}");
                return;
            }

            StartRequest request;
            string invalidField;
            if (!ParseStart(bundle, out request, out invalidField))
            {
                // Log only the rejected field name; never expose session secrets.
                Log.Error("WMP_LIFECYCLE start_session_rejected reason=invalid_start_arguments field=" + invalidField);
                Respond(appId, remotePort, id, "error",
                    "{\"error\":\"invalid_start_arguments\",\"field\":" +
                    JsonQuote(invalidField) + "}");
                return;
            }

            Thread worker;
            lock (Gate)
            {
                if (_workerActive)
                {
                    Log.Error("WMP_LIFECYCLE start_session_rejected reason=engine_busy");
                    Respond(appId, remotePort, id, "error",
                        "{\"error\":\"engine_busy\"}");
                    return;
                }

                _workerActive = true;
                _stopRequested = false;
                _statsEnabled = false;
                _statsSnapshotPending = false;
                ConnectionStatusMessages.Clear();
                _connectionStatusDispatchScheduled = false;
                Event(appId, remotePort, "StatsStateMsg: " + (request.PerformanceStats != 0 ? "1" : "0"), null);
                _stageAppId = appId;
                _stageRemotePort = remotePort;
                StageMessages.Clear();
                DiagnosticLogs.Clear();
                worker = new Thread(delegate() { RunSession(request, appId, remotePort); });
                worker.IsBackground = true;
                _worker = worker;
            }

            App.SetExitDeferred(request.DeferExitUntilReleased != 0);
            Log.Info("WMP_LIFECYCLE worker_created requestId=" + id);
            Respond(appId, remotePort, id, "ok", "{\"accepted\":true}");
            Log.Info("WMP_LIFECYCLE start_session_accepted requestId=" + id);
            try
            {
                Log.Info("WMP_LIFECYCLE worker_start_begin");
                worker.Start();
                Log.Info("WMP_LIFECYCLE worker_start_returned");
            }
            catch (Exception ex)
            {
                Log.Error("WMP_LIFECYCLE worker_start_failed " + ex);
                lock (Gate)
                {
                    _workerActive = false; _worker = null;
                    _stageAppId = null; _stageRemotePort = null;
                    StageMessages.Clear();
                }
                Event(appId, remotePort, "streamTerminated: -1",
                    "WMP worker start failed: " + ex.Message);
                App.RequestExitAfterSession();
            }
        }

        private static void StopSession(string appId, string remotePort, string id)
        {
            Log.Info("WMP_LIFECYCLE stop_session_begin requestId=" + id);
            RecordDiagnostic("session_stop_requested reason=stop_session_command requestId=" +
                (id ?? "<missing>"));
            bool active;
            lock (Gate)
            {
                active = _workerActive;
                if (active) _stopRequested = true;
            }

            if (active)
            {
                Log.Info("WMP_LIFECYCLE stop_session_queued requestId=" + id);
                Respond(appId, remotePort, id, "ok", "{\"stopQueued\":true}");
                return;
            }

            try
            {
                Log.Info("WMP_LIFECYCLE idle_engine_stop_begin");
                if (_engine != null) _engine.Stop();
                Log.Info("WMP_LIFECYCLE idle_engine_stop_complete");
            }
            catch (Exception ex) { Log.Error("WMP_LIFECYCLE idle_engine_stop_failed " + ex); }
            Respond(appId, remotePort, id, "ok", "{\"stopped\":true}");
            Event(appId, remotePort, "streamTerminated: 0", null);
            App.RequestExitAfterSession();
        }

        private static void ReleaseSession(string appId, string remotePort, string id)
        {
            // Run the release barrier away from the MessagePort callback thread.
            // It must not allow WMP to exit while the session worker or any native
            // HTTP operation submitted before this command is still active.
            ThreadPool.QueueUserWorkItem(delegate
            {
                try
                {
                    Thread worker;
                    lock (Gate) worker = _worker;
                    if (worker != null && worker != Thread.CurrentThread && worker.IsAlive)
                        worker.Join();

                    NativeHttpIdle.WaitOne();
                    Respond(appId, remotePort, id, "ok", "{\"released\":true}");
                    Log.Info("WMP_LIFECYCLE deferred_exit_released after_session_and_native_http_idle");
                    App.ReleaseExitAfterSession();
                }
                catch (Exception ex)
                {
                    Log.Error("WMP_LIFECYCLE deferred_exit_release_failed " + ex);
                    Respond(appId, remotePort, id, "error", "{\"error\":\"release_failed\"}");
                }
            });
        }

        private static void BeginNativeHttpOperation()
        {
            lock (NativeHttpActivityGate)
            {
                _nativeHttpPendingOperations++;
                NativeHttpIdle.Reset();
            }
        }

        private static void EndNativeHttpOperation()
        {
            lock (NativeHttpActivityGate)
            {
                if (_nativeHttpPendingOperations > 0)
                    _nativeHttpPendingOperations--;
                if (_nativeHttpPendingOperations == 0)
                    NativeHttpIdle.Set();
            }
        }

        private static bool StopWasRequested()
        {
            lock (Gate) return _stopRequested;
        }

        // Performance sampling, formatting and MessagePort delivery run independently
        // from the session lifecycle worker. No engine statistics are queried while the
        // overlay is disabled; the native ESPlus playback-clock sampler remains untouched.
        private static void RunPerformanceStatsLoop(StartRequest request, string appId,
                                                    string remotePort, ManualResetEvent stop)
        {
            DateTime nextStatsMessage = DateTime.UtcNow;
            uint lastReportedPlayerErrors = 0;
            bool sessionInfoSent = false;
            WaitHandle[] waitHandles = new WaitHandle[] { stop, StatsStateChanged };
            while (true)
            {
                bool collectStats;
                lock (Gate) collectStats = _statsEnabled;
                if (!collectStats)
                {
                    if (WaitHandle.WaitAny(waitHandles) == 0)
                        break;
                    nextStatsMessage = DateTime.UtcNow;
                    continue;
                }

                int waitMilliseconds = (int)Math.Max(0,
                    Math.Min(Int32.MaxValue, (nextStatsMessage - DateTime.UtcNow).TotalMilliseconds));
                int waitResult = WaitHandle.WaitAny(waitHandles, waitMilliseconds);
                if (waitResult == 0)
                    break;
                if (waitResult == 1)
                    continue;
                try
                {
                    lock (StatsCollectionGate)
                    {
                    // The loop may have passed its outer enabled check just before
                    // ToggleStats() acquired StatsCollectionGate and disabled collection.
                    // Recheck under the gate before querying any overlay-only engine data.
                    lock (Gate) collectStats = _statsEnabled;
                    if (!collectStats) { nextStatsMessage = DateTime.UtcNow; continue; }

                    if (_engine == null || _engine.Running() == 0) break;
                    var stats = new EngineApi.Stats();
                    stats.StructSize = Marshal.SizeOf(typeof(EngineApi.Stats));
                    if (_engine.GetStats(ref stats) != 0)
                    {
                        nextStatsMessage = DateTime.UtcNow.AddSeconds(1);
                        continue;
                    }
                    lock (Gate) collectStats = _statsEnabled;
                    if (!collectStats) { nextStatsMessage = DateTime.UtcNow; continue; }

                    if (stats.Errors > lastReportedPlayerErrors)
                    {
                        lastReportedPlayerErrors = stats.Errors;
                        string playerError = "ESPlus player error 0x" +
                            stats.LastError.ToString("X", CultureInfo.InvariantCulture);
                        RecordDiagnostic("player error callback observed: " + playerError +
                            ", total=" + stats.Errors.ToString(CultureInfo.InvariantCulture));
                        SendStatsEventIfEnabled(appId, remotePort,
                            "wmpPlayerError: " + stats.LastError.ToString(CultureInfo.InvariantCulture),
                            playerError);
                    }

                    var streamInfo = new EngineApi.StreamInfo();
                    streamInfo.StructSize = Marshal.SizeOf(typeof(EngineApi.StreamInfo));
                    if (_engine.GetStreamInfo(ref streamInfo) != 0)
                        streamInfo = new EngineApi.StreamInfo();
                    lock (Gate) collectStats = _statsEnabled;
                    if (!collectStats) { nextStatsMessage = DateTime.UtcNow; continue; }

                    uint opusSoftwareDecodeAverageUs = streamInfo.AudioCodec == 4
                        ? _engine.TakeOpusSoftwareDecodeAverageUs() : 0;
                    var captureTiming = new EngineApi.CaptureTimingInfo();
                    captureTiming.StructSize = Marshal.SizeOf(typeof(EngineApi.CaptureTimingInfo));
                    if (_engine.GetCaptureTimingInfo(ref captureTiming) != 0)
                        captureTiming = new EngineApi.CaptureTimingInfo();

                    if (!sessionInfoSent &&
                        (request.AudioEnabled == 0 || streamInfo.AudioCodec != 0))
                    {
                        string sessionInfo = "StatsSessionInfoMsg: " +
                            (captureTiming.Supported != 0 ? "1|0\n" : "0|0\n") +
                            FormatSessionInfo(request, streamInfo,
                                _engine.GetRequestedAudioQuality(), _engine.GetHostReportedAudioQuality());
                        if (SendStatsEventIfEnabled(appId, remotePort, sessionInfo, null))
                            sessionInfoSent = true;
                    }

                    lock (Gate) collectStats = _statsEnabled;
                    if (!collectStats) { nextStatsMessage = DateTime.UtcNow; continue; }

                    string formattedStats = FormatStats(request, streamInfo, opusSoftwareDecodeAverageUs);
                    SendStatsUpdateIfEnabled(appId, remotePort, formattedStats);

                    if (stop.WaitOne(0)) break;
                    lock (Gate) collectStats = _statsEnabled;
                    if (!collectStats) { nextStatsMessage = DateTime.UtcNow; continue; }

                    if (streamInfo.HostLatencyMaxTenthsMs != 0)
                    {
                        string hostLatency = "HostLatencyMsg: " +
                            (streamInfo.HostLatencyMinTenthsMs / 10.0).ToString("0.0", CultureInfo.InvariantCulture) + "," +
                            (streamInfo.HostLatencyMaxTenthsMs / 10.0).ToString("0.0", CultureInfo.InvariantCulture) + "," +
                            (streamInfo.HostLatencyAvgTenthsMs / 10.0).ToString("0.0", CultureInfo.InvariantCulture);
                        SendStatsEventIfEnabled(appId, remotePort, hostLatency, null);
                    }
                    lock (Gate) collectStats = _statsEnabled;
                    if (!collectStats) { nextStatsMessage = DateTime.UtcNow; continue; }

                    string graphMessage = "GraphMsg: " +
                        streamInfo.NetworkRttMs.ToString(CultureInfo.InvariantCulture) + "," +
                        streamInfo.NetworkVarianceMs.ToString(CultureInfo.InvariantCulture) + "," +
                        streamInfo.VideoDroppedFramesInterval.ToString(CultureInfo.InvariantCulture) + "," +
                        streamInfo.AudioFecRecovered.ToString(CultureInfo.InvariantCulture) + "," +
                        streamInfo.AudioFecFailed.ToString(CultureInfo.InvariantCulture) + "," +
                        streamInfo.AudioFecOutOfOrder.ToString(CultureInfo.InvariantCulture) + "," +
                        captureTiming.SampleCount.ToString(CultureInfo.InvariantCulture) + "," +
                        captureTiming.MinLatencyUs.ToString(CultureInfo.InvariantCulture) + "," +
                        captureTiming.MaxLatencyUs.ToString(CultureInfo.InvariantCulture) + "," +
                        captureTiming.AverageLatencyUs.ToString(CultureInfo.InvariantCulture);
                    SendStatsEventIfEnabled(appId, remotePort, graphMessage, null);

                    // Match EMSS: the first snapshot is reveal-ready only when it contains
                    // at least one measured statistics value, not merely because it was sent.
                    bool hasStatisticsValues =
                        streamInfo.VideoFpsReceived > 0 ||
                        streamInfo.VideoFpsDecoded > 0 ||
                        streamInfo.VideoFpsRendered > 0 ||
                        streamInfo.VideoFpsTotal > 0 ||
                        streamInfo.VideoDroppedFramesInterval > 0 ||
                        streamInfo.NetworkRttMs > 0 ||
                        streamInfo.HostLatencyMaxTenthsMs > 0 ||
                        captureTiming.SampleCount > 0 ||
                        streamInfo.AudioFecRecovered > 0 ||
                        streamInfo.AudioFecFailed > 0 ||
                        streamInfo.AudioFecOutOfOrder > 0;
                    SendStatsSnapshotCompleteIfEnabled(appId, remotePort, hasStatisticsValues);
                    }
                }
                catch (Exception ex)
                {
                    Log.Error("WMP performance statistics worker failed: " + ex.Message);
                }
                nextStatsMessage = DateTime.UtcNow.AddSeconds(1);
            }
        }

        private static void RunSession(StartRequest request, string appId, string remotePort)
        {
            Log.Info("WMP_LIFECYCLE session_worker_enter thread=" +
                Thread.CurrentThread.ManagedThreadId.ToString(CultureInfo.InvariantCulture));
            _activeSessionAppId = appId;
            _activeSessionRemotePort = remotePort;
            int result = -1;
            bool videoReady = false;
            bool gameModeStatusPublished = false;
            bool startupTimedOut = false;
            DateTime startupDeadline = DateTime.MaxValue;
            int lastAudioCodec = -1;
            int lastAudioInputCodec = -1;
            string diagnostic = null;
            int terminationCode = 0;
            DateTime nextDiagnosticLog = DateTime.UtcNow.AddSeconds(1);
            DateTime nextStatsMessage = DateTime.UtcNow;
            bool encryptionStatusPublished = false;
            ManualResetEvent statsStop = new ManualResetEvent(false);
            Thread statsThread = null;

            try
            {
                RecordDiagnostic("host session starting: video=" + request.VideoCodec + " " +
                    request.Width.ToString(CultureInfo.InvariantCulture) + "x" +
                    request.Height.ToString(CultureInfo.InvariantCulture) + "@" +
                    request.Fps.ToString(CultureInfo.InvariantCulture) +
                    "; bitrateKbps=" + request.Bitrate.ToString(CultureInfo.InvariantCulture) +
                    "; audio=" + (request.AudioEnabled != 0 ? "enabled" : "disabled") +
                    "; gameMode=" + (request.GameMode != 0 ? "on" : "off"));
                bool audioSyncPolicyEnabled = request.AudioEnabled != 0 &&
                    request.AudioSyncEnabled != 0;
                bool audioSyncDiagnosticsEnabled = request.DebugMode != 0 &&
                    audioSyncPolicyEnabled;
                RecordDiagnostic("audio sync policy: " +
                    (audioSyncPolicyEnabled ? "enabled" : "disabled"));
                RecordDiagnostic("audio sync diagnostics: " +
                    (audioSyncDiagnosticsEnabled ? "enabled" : "disabled"));
                RecordDiagnostic("frame pacing: " +
                    (request.FramePacing != 0 ? "enabled" : "disabled"));
                startupDeadline = DateTime.UtcNow.AddSeconds(StartupTimeoutSeconds);
                if (!NotifySupervisorStartupWatchdog(StartupTimeoutSeconds))
                {
                    diagnostic = "WMP could not arm the independent startup watchdog";
                    RecordDiagnostic(diagnostic);
                    Log.Error("WMP_LIFECYCLE startup_aborted_watchdog_unavailable");
                    _engine.Stop();
                    Event(appId, remotePort, "streamTerminated: -1", diagnostic);
                    return;
                }
                Log.Info("WMP_LIFECYCLE native_start_call_begin timeout_seconds=" +
                    StartupTimeoutSeconds.ToString(CultureInfo.InvariantCulture));
                var nativeConfig = new EngineApi.SessionConfig();
                nativeConfig.Host = request.Host;
                nativeConfig.Width = request.Width;
                nativeConfig.Height = request.Height;
                nativeConfig.Fps = request.Fps;
                nativeConfig.BitrateKbps = request.Bitrate;
                nativeConfig.RikeyHex = request.Rikey;
                nativeConfig.RikeyId = request.RikeyId;
                nativeConfig.AppVersion = request.AppVersion;
                nativeConfig.GfeVersion = request.GfeVersion;
                nativeConfig.RtspUrl = request.RtspUrl;
                nativeConfig.ServerCodecModeSupport = request.CodecMode;
                nativeConfig.VideoCodec = request.VideoCodec;
                nativeConfig.Hdr = request.Hdr;
                nativeConfig.AudioConfig = request.AudioConfig;
                nativeConfig.FullRange = request.FullRange;
                nativeConfig.AudioEnabled = request.AudioEnabled;
                nativeConfig.GameMode = request.GameMode;
                nativeConfig.DebugMode = request.DebugMode;
                nativeConfig.AudioSyncEnabled = request.AudioSyncEnabled;
                nativeConfig.FramePacingEnabled = request.FramePacing;
                nativeConfig.DolbyPassthroughEnabled = request.OpticalOutputEnabled;
                nativeConfig.PerformanceStatsEnabled = 0;
                nativeConfig.ConnectionWarningsEnabled = request.DisableWarnings == 0 ? 1 : 0;
                nativeConfig.AudioPlaybackMode = request.AudioPlaybackMode;
                result = _engine.StartConfiguredSession(ref nativeConfig);

                RecordDiagnostic("host StartSessionConfig returned " + result.ToString(CultureInfo.InvariantCulture));
                // Flush startup callbacks immediately after the blocking native
                // startup call returns; do not wait for the periodic fallback.
                SendNewNativeDiagnosticLogs(appId, remotePort);
                // The Debug Mode WebApp can now retrieve the native startup trace,
                // including ESPlus window/display and prepare diagnostics.
                Event(appId, remotePort, "wmpDiagnosticReady", null);
                if (result != 0)
                {
                    Log.Error("WMP_LIFECYCLE native_start_failed result=" + result.ToString(CultureInfo.InvariantCulture));
                    int nativeCode = _engine.ReadLastError(out diagnostic);
                    if (nativeCode == 0) nativeCode = result;
                    RecordDiagnostic("native startup failure: code=" +
                        nativeCode.ToString(CultureInfo.InvariantCulture) +
                        (String.IsNullOrEmpty(diagnostic) ? String.Empty : ", diagnostic=" + diagnostic));
                    Log.Info("WMP_LIFECYCLE native_start_failure_stop_begin");
                    _engine.Stop();
                    Log.Info("WMP_LIFECYCLE native_start_failure_stop_complete");
                    NotifySupervisorStartupFinished();
                    Event(appId, remotePort, "streamTerminated: " +
                        nativeCode.ToString(CultureInfo.InvariantCulture),
                        String.IsNullOrEmpty(diagnostic)
                            ? "WMP engine start failed (code " + nativeCode.ToString(CultureInfo.InvariantCulture) + ")"
                            : diagnostic);
                    return;
                }

                if (DateTime.UtcNow >= startupDeadline)
                {
                    startupTimedOut = true;
                    diagnostic = "ESPlusPlayer startup timed out after " +
                        StartupTimeoutSeconds.ToString(CultureInfo.InvariantCulture) +
                        " seconds before video became ready";
                    RecordDiagnostic(diagnostic);
                    Log.Error("WMP_LIFECYCLE startup_timeout_before_session_loop");
                    Log.Info("WMP_LIFECYCLE startup_timeout_cleanup_begin");
                    _engine.Stop();
                    Log.Info("WMP_LIFECYCLE startup_timeout_cleanup_complete");
                    NotifySupervisorStartupFinished();
                    Event(appId, remotePort, "streamTerminated: -1", diagnostic);
                    return;
                }

                if (StopWasRequested())
                {
                    _engine.Stop();
                    NotifySupervisorStartupFinished();
                    Event(appId, remotePort, "streamTerminated: 0", null);
                    return;
                }

                Event(appId, remotePort, "Connection Established", null);

                while (_engine.Running() != 0)
                {
                    if (StopWasRequested()) break;
                    if (!videoReady && DateTime.UtcNow >= startupDeadline)
                    {
                        startupTimedOut = true;
                        terminationCode = -1;
                        diagnostic = "ESPlusPlayer startup timed out after " +
                            StartupTimeoutSeconds.ToString(CultureInfo.InvariantCulture) +
                            " seconds waiting for video readiness";
                        RecordDiagnostic(diagnostic);
                        Log.Error("WMP_LIFECYCLE startup_timeout_waiting_for_video_ready");
                        break;
                    }

                    int audioCodec = _engine.GetActiveAudioCodec();
                    if (audioCodec != lastAudioCodec)
                    {
                        string codec = audioCodec == 3 || audioCodec == 5 ? "E-AC-3" :
                            audioCodec == 2 ? "AC-3" :
                            audioCodec == 1 ? "OPUS" :
                            audioCodec == 4 || audioCodec == 6 || audioCodec == 7 ? "PCM" : "PENDING";
                        Event(appId, remotePort, "wmpAudioCodec: " + codec, null);
                        lastAudioCodec = audioCodec;

                        if (audioCodec != 0 && lastAudioInputCodec < 0)
                        {
                            var audioStreamInfo = new EngineApi.StreamInfo();
                            audioStreamInfo.StructSize = Marshal.SizeOf(typeof(EngineApi.StreamInfo));
                            if (_engine.GetStreamInfo(ref audioStreamInfo) == 0)
                            {
                                uint inputCodec = audioStreamInfo.AudioInputCodec;
                                string inputCodecName = inputCodec == 1 ? "OPUS" :
                                    inputCodec == 2 ? "AC-3" :
                                    inputCodec == 3 ? "E-AC-3" : null;
                                if (inputCodecName != null)
                                    Event(appId, remotePort, "wmpAudioInputCodec: " + inputCodecName, null);
                                lastAudioInputCodec = (int)inputCodec;
                            }
                        }
                    }

                    int nativeVideoReady = _engine.VideoReady();
                    if (!videoReady && nativeVideoReady != 0)
                    {
                        if (!NotifySupervisorStartupReady())
                        {
                            startupTimedOut = true;
                            terminationCode = -1;
                            diagnostic = "WMP could not disarm the independent startup watchdog after video readiness";
                            RecordDiagnostic(diagnostic);
                            Log.Error("WMP_LIFECYCLE startup_failed_watchdog_disarm");
                            break;
                        }
                        videoReady = true;
                        Log.Info("WMP ESPlus playback clock advanced after video start");

                        // Publish the profile only after the native decoder has accepted video.
                        // VideoHdrActive is latched from the actual decode-unit HDR state; the
                        // requested HDR toggle alone is not sufficient to select the PQ path.
                        var ambilightStreamInfo = new EngineApi.StreamInfo();
                        ambilightStreamInfo.StructSize = Marshal.SizeOf(typeof(EngineApi.StreamInfo));
                        if (_engine.GetStreamInfo(ref ambilightStreamInfo) == 0)
                        {
                            bool ambilightHdr = ambilightStreamInfo.VideoHdrActive != 0;
                            bool ambilightHevc = (ambilightStreamInfo.VideoFormat & 0x0F00u) != 0;
                            int ambilightColorSpace = request.Hdr != 0 && ambilightHevc ? 2 : 1;
                            bool ambilightFullRange = request.FullRange != 0;
                            Event(appId, remotePort, "AmbilightProfile: " +
                                (ambilightHdr ? "1" : "0") + "|" +
                                ambilightColorSpace.ToString(CultureInfo.InvariantCulture) + "|" +
                                (ambilightFullRange ? "1" : "0"), null);
                        }
                        // Reveal video immediately; the deferred AVOC worker reports
                        // its setter-confirmed state asynchronously below.
                        Event(appId, remotePort, "displayVideo", null);

                        statsStop.Reset();
                        statsThread = new Thread(delegate()
                        {
                            RunPerformanceStatsLoop(request, appId, remotePort, statsStop);
                        });
                        statsThread.IsBackground = true;
                        statsThread.Name = "WMP-PerformanceStats";
                        statsThread.Start();
                    }
                    if (videoReady && !gameModeStatusPublished)
                    {
                        int cloudGameModeStatus = _engine.GetCloudGameModeStatus();
                        if (cloudGameModeStatus >= 0)
                        {
                            Event(appId, remotePort, "GameModeStatus: " +
                                (cloudGameModeStatus != 0 ? "1" : "0"), null);
                            gameModeStatusPublished = true;
                        }
                    }
                    if (DateTime.UtcNow >= nextStatsMessage)
                    {
                        // Encryption status belongs to the stream transition, not to
                        // the optional performance overlay. Publish it independently
                        // so the native engine shows the same transition indicator as EMSS.
                        if (!encryptionStatusPublished)
                        {
                            int encryptionStatus = _engine.GetEncryptionStatus();
                            if (encryptionStatus >= 0)
                            {
                                Event(appId, remotePort,
                                    "EncryptionStatusMsg: " + encryptionStatus.ToString(CultureInfo.InvariantCulture), null);
                                encryptionStatusPublished = true;
                            }
                        }

                        // Performance statistics are collected by the dedicated worker.
                        nextStatsMessage = DateTime.UtcNow.AddSeconds(1);
                    }

                    if (DateTime.UtcNow >= nextDiagnosticLog)
                    {
                        // Refresh the native ring buffer after each lifecycle snapshot so
                        // callbacks emitted after startup (prepare_async_done/start) are visible.
                        SendNewNativeDiagnosticLogs(appId, remotePort);
                        nextDiagnosticLog = DateTime.UtcNow.AddSeconds(1);
                    }

                    Thread.Sleep(200);
                }

                Log.Info("WMP_LIFECYCLE engine_running_loop_exited");
                if (!videoReady && !StopWasRequested())
                {
                    if (!startupTimedOut)
                    {
                        terminationCode = -1;
                        diagnostic = "WMP stream ended before ESPlusPlayer video became ready";
                        RecordDiagnostic(diagnostic);
                    }
                }
                else
                {
                    terminationCode = _engine.ReadLastError(out diagnostic);
                }
                Log.Info("WMP_LIFECYCLE terminal_error_read code=" +
                    terminationCode.ToString(CultureInfo.InvariantCulture) +
                    " diagnostic=" + (diagnostic ?? "<none>"));
                RecordDiagnostic("host session ended: code=" + terminationCode.ToString(CultureInfo.InvariantCulture) +
                    (String.IsNullOrEmpty(diagnostic) ? String.Empty : ", diagnostic=" + diagnostic));
                statsStop.Set();
                if (statsThread != null && statsThread.IsAlive) statsThread.Join();
                Log.Info("WMP_LIFECYCLE engine_stop_after_loop_begin");
                _engine.Stop();
                Log.Info("WMP_LIFECYCLE engine_stop_after_loop_complete");
                if (!videoReady) NotifySupervisorStartupFinished();
                Event(appId, remotePort, "streamTerminated: " +
                    terminationCode.ToString(CultureInfo.InvariantCulture), diagnostic);
            }
            catch (Exception ex)
            {
                Log.Error("WMP_LIFECYCLE session_worker_exception " + ex);
                statsStop.Set();
                if (statsThread != null) statsThread.Join();
                try { _engine.Stop(); } catch (Exception stopError) {
                    Log.Error("WMP_LIFECYCLE engine_stop_after_exception_failed " + stopError);
                }
                if (!videoReady) NotifySupervisorStartupFinished();
                RecordDiagnostic("host worker exception: " + ex.GetType().Name + ": " + ex.Message);
                Event(appId, remotePort, "streamTerminated: -1",
                    "WMP host session worker failed: " + ex.Message);
                Log.Error("session worker failed: " + ex);
            }
            finally
            {
                statsStop.Set();
                if (statsThread != null && statsThread.IsAlive) statsThread.Join();
                Log.Info("WMP_LIFECYCLE session_worker_finally_begin");
                lock (Gate)
                {
                    _workerActive = false;
                    _worker = null;
                    _stopRequested = false;
                    _statsEnabled = false;
                    _statsSnapshotPending = false;
                    if (_engine != null) _engine.SetPerformanceStatsEnabled(0);
                    _stageAppId = null;
                    _stageRemotePort = null;
                    StageMessages.Clear();
                    ConnectionStatusMessages.Clear();
                    _connectionStatusDispatchScheduled = false;
                }
                // Deliver the final buffered host/native diagnostics before the
                // orderly process-exit handshake closes this MessagePort.
                SendNewNativeDiagnosticLogs(appId, remotePort);
                Event(appId, remotePort, "wmpDiagnosticReady", null);
                Log.Info("WMP_LIFECYCLE session_worker_bookkeeping_cleared");
                App.RequestExitAfterSession();
                _activeSessionAppId = null;
                _activeSessionRemotePort = null;
                Log.Info("WMP_LIFECYCLE session_worker_finally_complete");
            }
        }
    }
}
