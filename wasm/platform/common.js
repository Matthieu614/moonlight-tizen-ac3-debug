// Copyright (c) 2012 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// JavaScript module pattern, see: https://en.wikipedia.org/wiki/Unobtrusive_JavaScript#Namespaces
// In essence, we define an anonymous function which is immediately called and
// returns a new object. The new object contains only the exported definitions;
// all other definitions in the anonymous function are inaccessible to external code.
var common = (function() {
  var wasmModuleStarted = false;

  // Global startup flag: true means the WASM path was blocked by the preflight check.
  window.WASM_COMPATIBILITY_FAILED = false;

  function checkWasmCompatibility() {
    // This check must run before moonlight-wasm.js is injected. At this stage,
    // only browser-level WebAssembly support can be tested without loading the module.
    return typeof WebAssembly === 'object' &&
      typeof WebAssembly.instantiate === 'function' &&
      typeof WebAssembly.validate === 'function';
  }

  function createWASMModule() {
    if (wasmModuleStarted) return;
    if (!checkWasmCompatibility()) {
      window.WASM_COMPATIBILITY_FAILED = true;
      console.warn('[common.js, createWASMModule] WASM startup blocked: WebAssembly is unavailable or incomplete.');
      return;
    }
    // SDL2's Emscripten backend obtains its WebGL target from Module.canvas.
    // The HTML element exists before either normal or direct-launch startup can
    // create the WASM module; pass it explicitly instead of relying on the
    // generated runtime to discover it implicitly.
    const canvas = document.getElementById('canvas');
    if (!canvas || typeof canvas.getContext !== 'function') {
      console.error('[common.js, createWASMModule] Cannot start WASM: the SDL/WebGL canvas is missing.');
      return;
    }

    wasmModuleStarted = true;

    Module = {
      canvas: canvas,
      onRuntimeInitialized: () => {
        console.log('%c[common.js, createWASMModule]', 'color: gray;', 'WASM runtime initialized.');
        updateStatus('RUNNING');

        if (typeof window.moduleDidLoad !== 'undefined') {
          window.moduleDidLoad();
        }
      },
      onAbort: () => {
        console.warn('%c[common.js, createWASMModule]', 'color: gray;', 'Warning: WASM abort called!');
      },
      onExit: (status) => {
        console.log('%c[common.js, createWASMModule]', 'color: gray;', 'WASM exit called. Status: ' + status + '.');
      },
    }; // Module

    const script = document.createElement('script');
    document.body.appendChild(script);
    script.src = "moonlight-wasm.js";
  }

  /**
   * Add the default "load" and "message" event listeners to the element with
   * id "listener".
   *
   * The "load" event is sent when the module is successfully loaded. The
   * "message" event is sent when the WasmModule posts a message using
   * PPB_Messaging.PostMessage() (in C) or pp::Instance().PostMessage() (in
   * C++).
   */
  var wasmMessageBridgeAttached = false;

  function attachWasmMessageBridge() {
    if (wasmMessageBridgeAttached) return;
    var listenerDiv = document.getElementById('listener');
    if (!listenerDiv) return;
    listenerDiv.addEventListener('message', handleMessage, true);
    wasmMessageBridgeAttached = true;
  }

  function attachDefaultListeners() {
    // Direct Smart Hub launches defer the WASM message bridge until the saved
    // engine is known. Native WMP needs neither the bridge nor WASM callbacks.
    if (window._directSmartHubLaunch) return;

    attachWasmMessageBridge();
    if (typeof window.attachListeners !== 'undefined') {
      window.attachListeners();
    }
  }

  /**
   * Return true when |s| starts with the string |prefix|.
   *
   * @param {string} s The string to search.
   * @param {string} prefix The prefix to search for in |s|.
   */
  function startsWith(s, prefix) {
    // indexOf would search the entire string, lastIndexOf(p, 0) only checks at
    // the first index, see: https://stackoverflow.com/a/4579228
    return s.lastIndexOf(prefix, 0) === 0;
  }

  /**
   * Called when the Wasm module sends a message to JavaScript (via
   * PPB_Messaging.PostMessage())
   *
   * This event listener is registered in createWasmModule above.
   *
   * @param {Event} message_event A message event. message_event.data contains
   *     the data sent from the Wasm module.
   */
  function handleMessage(message_event) {
    if (typeof message_event.data === 'string') {
      for (var type in defaultMessageTypes) {
        if (defaultMessageTypes.hasOwnProperty(type)) {
          if (startsWith(message_event.data, type + ':')) {
            func = defaultMessageTypes[type];
            func(message_event.data.slice(type.length + 1));
            return;
          }
        }
      }
    }

    if (typeof window.handleMessage !== 'undefined') {
      window.handleMessage(message_event);
    } else {
      console.log('%c[common.js, handleMessage]', 'color: gray;', 'Unhandled message: ' + message_event.data);
    }
  }

  /**
   * Called when the DOM content has loaded; i.e. the page's document is fully
   * parsed. At this point, we can safely query any elements in the document via
   * document.querySelector, document.getElementById, etc.
   *
   * @param {string} name The name of the example.
   * @param {string} tool The name of the toolchain, e.g. "glibc", "newlib" etc.
   * @param {string} path Directory name where .nmf file can be found.
   * @param {number} width The width to create the plugin.
   * @param {number} height The height to create the plugin.
   * @param {Object} attrs Optional dictionary of additional attributes.
   */
  function domContentLoaded(name, tool, path, width, height, attrs) {
    // If the page loads before the Native Client module loads, then set the
    // status message indicating that the module is still loading.  Otherwise,
    // do not change the status message.
    if (!window._directSmartHubLaunch) {
      updateStatus('Page loaded.');
    }
    attachDefaultListeners();

    if (window._directSmartHubLaunch) {
      // Load translations without refreshing or initializing the hidden main UI.
      window._directSmartHubLocalePromise = (window.i18n && typeof window.i18n.initForStream === 'function')
        ? window.i18n.initForStream()
        : Promise.resolve();
      window._directSmartHubLocalePromise.catch(function(error) {
        console.warn('[common.js] Could not load direct-stream translations:', error);
      });
      // The direct-launch engine is read from IndexedDB by index.js. Defer
      // both the WASM message bridge and runtime until that selection is known.
      // Native WMP must not install WASM callbacks or load the module.
      window.startDirectSmartHubWasm = function() {
        attachWasmMessageBridge();
        createWASMModule();
      };
    } else {
      // Normal startup waits until the localized UI has been displayed for 500 ms.
      window.startNormalStartupWasm = createWASMModule;
    }
  }

  /** Saved text to display in the element with id 'statusField'. */
  var statusText = 'NO-STATUSES';

  /**
   * Set the global status message. If the element with id 'statusField'
   * exists, then set its HTML to the status message as well.
   *
   * @param {string} opt_message The message to set. If null or undefined, then
   *     set element 'statusField' to the message from the last call to
   *     updateStatus.
   */
  function updateStatus(opt_message) {
    if (opt_message) {
      statusText = opt_message;
      console.log('%c[common.js, updateStatus]', 'color: gray;', 'Update status: ' + statusText);
    }
    var statusField = document.getElementById('statusField');
    if (statusField) {
      statusField.innerHTML = statusText;
    }
  }

  // The symbols to export.
  return {
    attachDefaultListeners: attachDefaultListeners,
    domContentLoaded: domContentLoaded,
    updateStatus: updateStatus
  };
}());

// Listen for the DOM content to be loaded. This event is fired when parsing of
// the page's document has finished.
document.addEventListener('DOMContentLoaded', function() {
  // Hold all normal application initialization until the HTML presentation ends.
  // Direct Smart Hub launches bypass the presentation and keep their immediate path.
  if (!window._directSmartHubLaunch && typeof window.startHtmlLaunchSplash === 'function') {
    var completionCalled = false;
    var started = window.startHtmlLaunchSplash(function() {
      completionCalled = true;
      common.domContentLoaded();

      // The window load event may have fired while the presentation was running.
      // Replay its normal startup handler only after common listeners are installed.
      if (window._normalLaunchWindowLoadPending && typeof window.onload === 'function') {
        window._normalLaunchWindowLoadPending = false;
        window.onload();
      }
    });
    if (started || completionCalled) return;
  }

  common.domContentLoaded();
});
