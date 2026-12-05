# Changelog

All notable changes to the independently maintained fidoboy Moonlight Tizen fork are recorded here.


## v1.3.5

### Added
- **New ambient backgrounds:** Added several new ambient backgrounds to the available list in Moonlight settings.
- **Native WMP frame pacing:** Implemented frame pacing in Moonlight's native WMP engine to improve video presentation and bring it in line with the comparable frame-pacing capabilities already available in Moonlight's classic EMSS engine.
- **Native WMP audio sync:** Added an optional *Audio sync* setting to the native WMP engine, analogous to the existing EMSS setting. When enabled, it attempts to keep the audio track synchronized with the video track throughout the streaming session.
- **Configurable software audio decoding:** Added a *Decoder mode* setting to force software decoding of the audio stream before it is passed to the TV. This should resolve the issue on some TV models that produce no sound when the Opus audio stream is passed directly to the TV firmware. In those cases, users can enable this option to force the legacy Moonlight decoding method, which always decoded audio in software unconditionally. The option is available when the EMSS streaming engine is active and Dolby Digital is disabled.

### Changed
- **Moonlight settings organization:** Relocated several settings to sections that better match their purpose, improving the clarity and consistency of the settings layout.
- **Moonlight Common C SDP parser const-correctness:** Applied the compatible upstream pointer-qualification fix to the unsigned SDP attribute parser while preserving the fork's stricter line-oriented integer parser.
- **Better performance in ambient backgrounds:** The app background has been replaced with a WebGL gradient to gain better performance on slow devices.

### Fixed
- **Samsung Smart Hub Preview publication interval:** Persist the timestamp of the last successful Preview publication in the app's existing IndexedDB store and check it before launching the Preview service. Moonlight now enforces Samsung's minimum 10-minute interval with an additional 10-second safety margin, preventing premature publication requests and unnecessary service launches.
- **Repeated Smart Hub quick launches:** Fixed stream-lifecycle flags that could remain set after a stream launched from a Smart Hub app card had ended while Moonlight was already open. The completed transition now clears its hiding state, and stream termination clears the normal-startup guard, allowing subsequent Smart Hub deeplinks to start another stream normally.
- **Ambilight empty video-plane frames:** Ignore captures whose NV12 chroma buffer is still uninitialized, preventing invalid colour output while the TV video plane is waking up.
- **Ambilight intermittent 0×0 capture dimensions:** Reuse the last validated video-plane dimensions when a successful capture omits them, avoiding incorrect request-size geometry and frame distortion.
- **Better native stream engine:** Added some enhancements and preroll buffers to make audio/video registration more reliable and robust. Also the nudge and catchup mechanisms have been enabled.

## v1.3.4

### Added
- **Native stream Game Mode in WMP:** Added support for the TV's native Game Mode during streaming. Controlled tests on a real TV confirmed a clear reduction in frame queue depth when enabled, resulting in faster control response.
- **WebGL ambient background animations:** Added a WebGL rendering path for ambient background animations on compatible devices, improving performance while reducing CPU and memory usage.
- **Host-client latency graph:** Added a graph to the performance statistics overlay that displays host-to-client latency measurements over time when the host provides this data, as supported by recent Vibeshine nightly builds.

### Changed
- **Navigation workload offloading:** Moved selected application navigation tasks to separate threads to keep interface interactions more responsive and fluid.
- **Application startup and app-list responsiveness:** Deferred non-essential synchronous device queries until the startup presentation completes, skipped unnecessary initialization during direct Smart Hub launches, and decoupled app-list rendering from background artwork and Smart Hub Preview processing.
- **Default streaming optimizations:** Enabled automatic bitrate optimization and host-side game settings optimization by default for new installations and preferences without a saved value. Existing user choices are preserved, so users who have manually disabled either option keep it disabled.
- **Installer TV discovery retry:** When the installer's initial REST API scan on port 8001 finds no TVs, the manual retry also checks the direct SDB port 26101, allowing TVs with Developer Mode enabled to be discovered even when the REST API is unavailable.
- **Installer refinements:** Improved device detection and made minor visual adjustments to the installer interface.

### Fixed
- **Performance statistics overlay lifecycle:** Improved on-demand statistics collection and overlay presentation across both streaming engines. Unified menu and keyboard activation, prevented unnecessary background collection, and serialized opening and closing transitions to avoid inconsistent intermediate states.
- **Settings dropdown initial selection:** Fixed dropdown controls in Settings not initially displaying the currently selected option.
- **Smart Hub quick stream startup:** Improved the robustness of stream launches from Samsung Smart Hub app cards, handling edge cases where a launch is triggered while the Moonlight interface is already open or another stream is already in progress.
- **Native WMP control-channel lifecycle:** Hardened control-input forwarding so it uses only an already-established communication channel and never attempts to reconnect or start the native WMP service when that channel is unavailable. This prevents control messages from interfering with WMP service startup or shutdown.

## v1.3.3

### Added
- **Linux AppImage distribution:** Packaged the installer as a self-contained AppImage with its desktop entry and application icon. On GNOME, the AppImage registers a local launcher and icon so the running window is correctly associated with its dock entry.
- **macOS distribution:** Replaced ZIP archives with DMG disk images for Intel and Apple Silicon. Each image contains the application bundle with its icon and an Applications shortcut for drag-and-drop installation.

### Fixed
- **Windows installer download:** Corrected the published executable filename and its release download link so they match.
- **Signing certificate profile handling:** Validate both author and distributor certificates before reusing a saved profile, including their validity periods. Correctly read certificate metadata from the profile's author certificate, support legacy profile locations, and let users keep an existing author certificate or explicitly generate a new Moonlight certificate.
- **Installer result transition:** Fixed the progress controls' state when the wizard moves from the installation operation to its final result page.

## v1.3.2

### Added
- **Standalone desktop installer:** Added self-contained installers for Windows (x64), Linux (x64), macOS (Intel), and macOS (Apple Silicon). Each installer bundles the required components, including the Moonlight Tizen app, and transfers the app to the TV, so users do not need to install .NET, Python, Tizen Studio or Apps2Samsung.

### Changed
- Minor cosmetic interface changes.
- **Early WASM/EMSS compatibility detection:** Added early compatibility checks as groundwork for planned Tizen 5.0 backward compatibility, which aims to expand the supported device range below the current Tizen 5.5 baseline.

## v1.3.1

### Added
- **Live stream indicators in the performance overlay:** Added compact visual indicators for the active streaming engine, negotiated video codec and HDR, audio codec, decoding mode and channel layout, network connection type, and confirmed Game Mode. Each indicator lights up according to the effective state detected or negotiated for the current streaming session, rather than merely reflecting the saved preferences.
- **Performance statistics overlay opacity:** Added an adjustable opacity slider (0–100%) for the overlay's background panel, with a default value of 70%. The setting is saved independently of the main performance statistics toggle and does not affect the opacity of the text or graphs.

### Changed
- **Two-package distribution restored:** Restored the separate standard and ForceGM Moonlight packages. The standard package leaves Game Mode handling unchanged, while the ForceGM variant forces Game Mode for TV models that require it to provide correct streaming performance. This lets users choose the appropriate package for their TV instead of applying ForceGM universally.
- **Stream shutdown sequence:** Made the closing transition report its work in a visible, sequential status flow. WMP service termination, Ambilight shutdown, local audio restoration, optional remote application closure, and return to the Apps view are handled in order. Each operation has a bounded wait; failures and timeouts are recorded without preventing the interface from recovering.
- **Closing transition feedback:** Ensure a status is visible as soon as the closing transition appears, avoiding an initially blank progress screen. Preserve the established local audio restoration message.
- **Remote application lifecycle:** Restrict host-side application closure to the startup-failure and orderly-shutdown paths where it is appropriate, and honor the corresponding setting. Do not send a remote quit request for failures after playback has begun or when the setting is disabled.
- **Moonlight Common C upstream improvements (issue [#63](https://github.com/fidoboy/moonlight-tizen-ac3/issues/63)):** Integrated the applicable upstream improvements into the Tizen fork:
  - Improved video depacketization reliability through safer concurrent access to decoder state and frame data, more robust frame-loss and refresh handling, and safer queue and shutdown processing.
  - Reduced the risk of network-statistics queries blocking stream processing by using non-blocking access to ENet synchronization and retaining the latest available round-trip-time estimate.
  - Improved timing reliability on POSIX systems by using a monotonic clock where supported.
  - Enabled the C11 language features required by the library's atomic and synchronization code.
  - Preserved the fork's Tizen-specific platform, renderer, networking and Dolby Digital/AC-3/E-AC-3 adaptations.

### Fixed
- **Remote application shutdown from Smart Hub shortcuts:** Fixed an issue that prevented the remote application's shutdown request from being completed correctly, even when the corresponding setting was enabled, for streams launched from Smart Hub shortcuts using the native WMP engine. WMP now remains available until Moonlight has completed the remote shutdown request and all pending native HTTP operations.
- **Automatic optimal bitrate setting:** Fixed the automatic optimal-bitrate mode continuing to overwrite the manually configured bitrate after the mode had been disabled.
- **Native WMP engine lifecycle:** Fixed several issues in the initialization and handling of the native WMP engine, particularly during quick launches from Samsung Smart Hub shortcuts.
- **Video depacketizer concurrency:** Applied the compatible upstream synchronization and state-management fixes while retaining defensive handling for the Tizen integration.
- **Stream-closing status progression:** Prevented later shutdown operations from prematurely replacing earlier status messages, and ensured each stage advances only after the preceding operation completes, fails, or times out.


## v1.3.0

### Added
- **Experimental native WMP streaming engine:** Added a selectable native playback engine alongside the existing EMSS engine. The engine can be selected from the Streaming engine setting in the interface; EMSS remains the recommended option, while the native WMP/ESPlusPlayer implementation is experimental and may not deliver optimal results on every TV model. This implementation would not have been possible without the outstanding research and technical investigations carried out by [janowski.m](https://github.com/WMP/moonlight-tizen50), which provided the essential groundwork for bringing native WMP streaming to Moonlight for Tizen.
- **Experimental Ambilight integration:** Added an optional feature that captures the TV's decoded video plane during streaming, derives ambient colours from the image, and sends them to a WLED controller using the WLED realtime DRGB UDP protocol. Enable it from the Ambilight setting and enter the controller's IPv4 address. The implementation relies on a Samsung video-capture API and is available only on compatible TVs running Tizen 6.5 or later; hardware and firmware compatibility is not guaranteed. Ambilight operates independently of the selected streaming engine and is stopped when the stream ends. This integration builds on the work of [RitwickVerma's TizenAmbilight project](https://github.com/RitwickVerma/TizenAmbilight), whose research and implementation provided the foundation for bringing Ambilight support to Moonlight for Tizen.
- **Xbox Share button support:** Added support for the Share button on Xbox controllers. On the tested hardware running Tizen 6, Chromium M76 does not expose this button through the Gamepad API, so input from Share cannot currently be detected. Compatibility with newer browser-engine versions remains unverified. The button mapping is nevertheless implemented in Moonlight so it can be used by the app or forwarded to the host if a future Tizen version exposes the input.
- **Streaming menu activation:** Added a setting to invoke the streaming menu by holding the Select button, allowing users to choose this gamepad shortcut.
- **Mouse emulation stick selection:** Added a setting to choose whether the left or right gamepad stick controls mouse movement when START-based mouse emulation is enabled. The right stick remains the default, and the other stick is used for scrolling.
- **Gamepad test dialog dismissal:** Added the option to close the controller test dialog by holding the B button for more than one second. The Back button on the TV remote remains available to close the dialog.
- **Opus hardware passthrough:** Added direct Opus audio passthrough to EMSS, attempting hardware decoding first and falling back to libopus 1.6.1 software decoding when EMSS rejects the hardware track configuration.
- **Dolby Digital software decoding:** Added real-time AC-3/E-AC-3 decoding to PCM for EMSS streams when Dolby Digital (DD) is enabled and the Dolby decoding mode is set to **Software**. This provides software-decoded PCM output instead of Dolby bitstream passthrough; Hardware mode retains the existing passthrough path.
- **Manual app artwork regeneration:** Added a dedicated control in the Apps view to rebuild all application artwork for the selected host on demand. It refreshes the host's application list, forcibly retrieves the current images and regenerates their local cached artwork and Samsung Smart Hub Preview thumbnails, allowing stale, changed, missing or damaged cached images to be reconciled manually. This is an explicit recovery/maintenance action and is not required during normal use; routine app-list refreshes continue to reuse valid cached images without downloading them all again. The gamepad test control is also available from the Apps view when a controller is connected.

### Changed
- **Dolby Digital audio fallback:** The host no longer needs to provide a Dolby Digital audio stream. When available, the host-provided stream remains the preferred option. If Dolby Digital is enabled in Moonlight but cannot be negotiated with the host, Moonlight attempts to transcode the received OPUS audio to E-AC-3 in real time.
- **Audio-aware optimal bitrate calculation:** Improved the optimal streaming bitrate calculation performed after each host negotiation to account for audio stream requirements. The calculation now considers the negotiated audio codec, audio quality mode, and number of audio channels when determining the recommended streaming bitrate.
- **Expanded System Info diagnostics:** Extended the System Info panel with additional TV and network details, including firmware version, TV model series, model name and model group, Developer Mode status and configured IP address, the TV's local IP address, active network connection type (Wi-Fi or Ethernet), and Internet connectivity status. The existing application and Tizen platform version information is retained.
- **Moonlight Common C:** Updated the bundled library with various fixes and improvements.
- **Expanded performance statistics overlay:** Expanded the information provided by the performance statistics overlay with additional audio and playback diagnostics, including the received audio quality, the audio decoder operating mode (Hardware or Software), and decoding latency when using software decoding. The layout has also been refined to make better use of the available space, grouping frame-rate metrics on a single line and separating the remaining statistics with a subtle divider.
- **Settings section navigation:** Kept the right-hand pane and its controls visible while navigating between settings sections, dimming the pane during the transition instead of hiding it.

### Fixed
- **Samsung Smart Hub Preview integration:** Fixed the application metadata so that Smart Hub Preview correctly displays the host name associated with the applications shown in its app cards.
- **Performance statistics robustness:** Made unavailable, invalid or incomplete video, network and audio measurements non-fatal. Invalid counters and timing intervals now produce unavailable placeholders instead of unsafe calculations, and unknown video formats no longer trigger assertions. Statistics overlay rendering errors are isolated from stream processing.
- **Performance statistics startup timing:** Kept the statistics overlay hidden until the startup transition has completely disappeared, then enforced an additional one-second delay before its first reveal.
- **Streaming with audio output disabled:** Kept the GameStream audio transport and UDP ping active while discarding received audio packets without decoding or routing them to a playback backend.
- **Settings page navigation and control visibility:** Fixed navigation issues that could leave controls at the bottom of the Moonlight settings page hidden or inaccessible.
- **Host status icon during startup:** Fixed an initialization issue that could leave a host card without its status icon when the host did not respond to a request in time.


## v1.2.3

### Changed
- **Interface localization:** Improved interface translations in several languages.
- **Background host services:** Improved the lifecycle and coordination of background services that query and maintain host status. Host polling now remains active across the Hosts, Apps and Settings views, pauses during streaming, and resumes appropriately afterward. Manual network discovery and Auto WOL recovery run independently without interrupting known-host polling; discovery excludes known hosts, while Auto WOL only updates the registered host whose server identity matches the target.

### Fixed
- **Streaming menu input isolation:** Fixed an issue where gamepad events continued to be forwarded to the host while the streaming menu was visible. The menu now takes ownership of input while open, preventing gamepad, keyboard and mouse events from reaching the remote session; normal remote input is restored when the menu closes.
- **Stale host connectivity after startup:** Reset persisted runtime connectivity and polling state when restoring saved hosts, ensuring their online status is verified against the network before they can be selected. This prevents hosts that were online in a previous session but are now offline from appearing available and failing later during application-list retrieval.

