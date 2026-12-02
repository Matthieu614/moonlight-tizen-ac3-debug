// Safely wraps IPv6 addresses in brackets for URL construction.
// IPv4 addresses and DNS hostnames do not contain colons, so they are untouched.
// Stable, host-scoped filenames prevent two hosts with the same app ID from
// overwriting one another's Smart Hub Preview artwork.
function getSmartHubPreviewFileName(serverUid, appId) {
  var hostKey = String(serverUid == null ? 'host' : serverUid).replace(/[^A-Za-z0-9_-]/g, '_');
  var appKey = String(appId == null ? 'app' : appId).replace(/[^A-Za-z0-9_-]/g, '_');
  return 'preview-v2-' + hostKey + '-' + appKey + '.jpg';
}

function formatAddressForUrl(address) {
  if (address && address.indexOf(':') !== -1 && address.indexOf('[') === -1) {
    return '[' + address + ']';
  }
  return address;
}

/**
 * Checks if a MAC address is locally administered (likely randomized).
 * Per IEEE 802, the second-least-significant bit (U/L bit) of the first octet
 * indicates a locally administered address when set to 1.
 * This means the second hex character of the MAC is one of: 2, 6, A, E.
 */
function isRandomMacAddress(macAddress) {
  if (!macAddress || macAddress === '00:00:00:00:00:00') {
    console.error('%c[utils.js, refreshServerInfo]', 'color: gray;', 'Error: Invalid MAC address: empty or all zeros');
    return false;
  }
  var firstOctet = parseInt(macAddress.split(':')[0], 16);
  if (isNaN(firstOctet)) {
    console.error('%c[utils.js, refreshServerInfo]', 'color: gray;', 'Error: Invalid MAC address format: ' + macAddress);
    return false;
  }
  // Check the U/L bit (bit 1) — if set, address is locally administered
  return (firstOctet & 0x02) !== 0;
}

function guuid() {
  return 'xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx'.replace(/[xy]/g, function(c) {
    var r = cryptoRand(16),
      v = c == 'x' ? r : (r & 0x3 | 0x8);
    return v.toString(16);
  });
}

function uniqueid() {
  return 'xxxxxxxxxxxxxxxx'.replace(/[x]/g, function() {
    return cryptoRand(16).toString(16);
  });
}

// Keep the in-memory Smart Hub Preview status cache bounded. Reinsert on
// access/update so the oldest, least recently used filename is evicted first.
var PREVIEW_IMAGE_STATUS_MAX_ENTRIES = 256;
function getPreviewImageStatus(fileName) {
  var status = window.previewImageStatus;
  if (!status || !Object.prototype.hasOwnProperty.call(status, fileName)) return undefined;
  var value = status[fileName];
  delete status[fileName];
  status[fileName] = value;
  return value;
}
function setPreviewImageStatus(fileName, saved) {
  if (!window.previewImageStatus) window.previewImageStatus = Object.create(null);
  var status = window.previewImageStatus;
  if (Object.prototype.hasOwnProperty.call(status, fileName)) delete status[fileName];
  status[fileName] = saved === true;
  while (Object.keys(status).length > PREVIEW_IMAGE_STATUS_MAX_ENTRIES) {
    var oldestFileName = Object.keys(status)[0];
    delete status[oldestFileName];
  }
}

function generateRemoteInputKey() {
  var array = new Uint8Array(16);
  window.crypto.getRandomValues(array);
  return Array.from(array, function(byte) {
    return ('0' + (byte & 0xFF).toString(16)).slice(-2);
  }).join('');
}

function generateRemoteInputKeyId() {
  // Value must be signed 32-bit int for correct behavior
  var array = new Int32Array(1);
  window.crypto.getRandomValues(array);
  return array[0];
}

// Based on OpenBSD arc4random_uniform()
function cryptoRand(upper_bound) {
  var min = (Math.pow(2, 32) - upper_bound) % upper_bound;
  var array = new Uint32Array(1);

  do {
    window.crypto.getRandomValues(array);
  } while (array[0] < min);

  return array[0] % upper_bound;
}

var _realGamepads = new Map();
function getConnectedGamepadMask() {
  var count = 0;
  var mask = 0;
  var gamepads = navigator.getGamepads ? navigator.getGamepads() : [];

  for (var i = 0; i < 16; i++) {
    var gamepad = gamepads[i];
    if (!gamepad || !gamepad.connected) {
      _realGamepads.delete(i);
      continue;
    }
    if (gamepad) {
      // See logic in gamepad.cpp
      // These must stay in sync!

      if (_realGamepads.get(i) !== gamepad.id) {
        _realGamepads.delete(i);
      }

      if (gamepad.timestamp !== 0) {
        _realGamepads.set(i, gamepad.id);
      }

      if (gamepad.timestamp === 0 && !_realGamepads.has(i)) {
        // On some platforms, Tizen returns "connected" gamepads that really 
        // aren't, so timestamp stays at zero. To work around this, we'll only
        // count gamepads that have a non-zero timestamp in our controller index.
        continue;
      }

      mask |= 1 << i;
      count++;
    }
  }

  console.log('%c[utils.js, getConnectedGamepadMask]', 'color: gray;', 'Detected: ' + count + ' gamepads.');
  return mask;
}

String.prototype.toHex = function() {
  var hex = '';
  for (var i = 0; i < this.length; i++) {
    hex += '' + this.charCodeAt(i).toString(16);
  }
  return hex;
}

function NvHTTP(address, clientUid, userEnteredAddress = '', macAddress) {
  // Constructor start
  this.hostname = address;
  this.address = address;
  this.userEnteredAddress = userEnteredAddress; // if the user entered an address, we keep it on hand to try when polling
  this.localAddress = '';
  this.externalIP = '';
  this.macAddress = macAddress;
  this.httpsPort = 0;
  this.httpPort = 0;
  this.externalPort = 0;
  this.clientUid = clientUid;
  this.serverUid = '';
  this.ppkstr = null;
  this._pollCount = 0;
  this._consecutivePollFailures = 0;
  this._pollCompletionCallbacks = [];
  this.paired = false;
  this.online = false;
  this.numofapps = 0;
  this.currentGame = 0;
  this.appVersion = '';
  this.gfeVersion = '';
  this.serverMajorVersion = 0;
  this.serverState = '';
  this.isNvidiaServerSoftware = false;
  this.gputype = '';
  this.supportedDisplayModes = {}; // key: y-resolution:x-resolution, value: array of supported frame rates
  this.autoWolEnabled = false; // Per-host Auto Wake-on-LAN setting

  _self = this;
  console.log('%c[utils.js, NvHTTP]', 'color: gray;', 'NvHTTP Object: \n' + this);
};

function _arrayBufferToBase64(buffer) {
  var binary = '';
  var bytes = new Uint8Array(buffer);
  var len = bytes.byteLength;

  for (var i = 0; i < len; i++) {
    binary += String.fromCharCode(bytes[i]);
  }

  return window.btoa(binary);
}

function _base64ToArrayBuffer(base64) {
  var binary_string = window.atob(base64);
  var len = binary_string.length;
  var bytes = new Uint8Array(len);

  for (var i = 0; i < len; i++) {
    bytes[i] = binary_string.charCodeAt(i);
  }

  return bytes.buffer;
}

NvHTTP.prototype = {
  getUid: function() {
    return this.isNvidiaServerSoftware ? '0123456789ABCDEF' : this.clientUid;
  },

  _openUrlWithTimeout: function(url, ppkstr, onRequestDispatched) {
    // Pre-flight check using native JS fetch to prevent dead IPs (like unreachable external IPs 
    // or unresolvable .local addresses) from permanently freezing the single-threaded C++ WASM network stack.
    var abortCtrl = (typeof AbortController !== 'undefined') ? new AbortController() : null;
    var timeoutId = setTimeout(function() {
      if (abortCtrl) abortCtrl.abort();
    }, 3000); // 3s max wait to see if the IP is a black hole

    // Use HTTP /serverinfo for the preflight to guarantee a 200 OK response and eliminate ALL console spam (like 404s).
    // We only rewrite the URL if it targets the Sunshine HTTPS port, preserving this function for generic use.
    var preflightUrl = url;
    var portIndex = url.indexOf(':' + this.httpsPort);
    if (portIndex !== -1) {
      // Extract the protocol and IP (e.g. 'https://192.168.1.5') and swap to HTTP
      var baseUrl = url.substring(0, portIndex).replace('https://', 'http://');
      preflightUrl = baseUrl + ':' + this.httpPort + '/serverinfo';
    }

    // This is only a reachability probe. no-cors allows an opaque response, so
    // cross-origin policy cannot turn a reachable host into a false negative.
    // DNS, connection-refused and other network failures still reject fetch().
    var fetchOptions = { mode: 'no-cors' };
    if (abortCtrl) fetchOptions.signal = abortCtrl.signal;

    return fetch(preflightUrl, fetchOptions).then(function() {
      clearTimeout(timeoutId);
      // In the Smart Hub direct-launch + WMP path, perform the authenticated
      // request through the already-running native WMP service. All other
      // startup paths retain the original WASM message bridge unchanged.
      var useNativeWmpHttp = window._directSmartHubLaunch &&
        typeof window.getSelectedStreamingEngine === 'function' &&
        window.getSelectedStreamingEngine() === 'ESPLUSPLAYER' &&
        window.ESPlusPlayerTransport &&
        typeof window.ESPlusPlayerTransport.openUrl === 'function';

      if (useNativeWmpHttp) {
        var nativeRequest = window.ESPlusPlayerTransport.openUrl(url, ppkstr);
        if (typeof onRequestDispatched === 'function') {
          try {
            onRequestDispatched();
          } catch (dispatchCallbackError) {
            console.warn('%c[utils.js, _openUrlWithTimeout]', 'color: gray;', 'Request-dispatched callback failed:', dispatchCallbackError);
          }
        }
        return nativeRequest.then(function(response) {
          var payload = response && response.payload ? response.payload : {};
          if (!response || response.status !== 'ok' ||
              typeof payload.dataBase64 !== 'string') {
            return Promise.reject(payload && typeof payload.code === 'number'
              ? payload.code : -1);
          }

          var responseBuffer = _base64ToArrayBuffer(payload.dataBase64);
          var responseBytes = new Uint8Array(responseBuffer);
          var binary = '';
          for (var i = 0; i < responseBytes.length; i++) {
            binary += String.fromCharCode(responseBytes[i]);
          }
          try {
            return decodeURIComponent(escape(binary));
          } catch (decodeError) {
            // Preserve the bytes as a binary string if the host response is
            // not valid UTF-8, matching the legacy bridge's string contract.
            return binary;
          }
        });
      }

      // Normal startup, EMSS, and every non-deeplink request continue using
      // the original authenticated WASM HTTP bridge.
      var wasmRequest = sendMessage('openUrl', [url, ppkstr, false, 5000]);
      if (typeof onRequestDispatched === 'function') {
        try {
          onRequestDispatched();
        } catch (dispatchCallbackError) {
          console.warn('%c[utils.js, _openUrlWithTimeout]', 'color: gray;', 'Request-dispatched callback failed:', dispatchCallbackError);
        }
      }
      return wasmRequest;
    }, function(e) {
      clearTimeout(timeoutId);
      // A timeout or network-level failure (including DNS and connection refused)
      // means the C++ request cannot succeed. Do not block its HTTP queue.
      console.warn('%c[utils.js, _openUrlWithTimeout]', 'color: orange;', 'Skipping unreachable URL after HTTP preflight failure: ' + url, e);
      return Promise.reject(-1); // Instantly fail (GS_FAILED), don't pass to C++!
    });
  },

  // Refreshes the server info using the base URL. This is useful for testing whether we can successfully ping a host at the base URL
  refreshServerInfo: function() {
    return this.refreshServerInfoAtAddress(this.address);
  },

  // Refreshes the server info using a given address. This is useful for testing whether we can successfully ping a host at a given address
  refreshServerInfoAtAddress: function(givenAddress) {
    var urlAddr = formatAddressForUrl(givenAddress);
    // Unpaired hosts have no established certificate trust, so HTTP is allowed.
    if (this.ppkstr == null) { // No pinned cert
      // Use HTTP if we have no pinned cert
      return this._openUrlWithTimeout('http://' + urlAddr + ':' + this.httpPort + '/serverinfo?' + this._buildUidStr(), this.ppkstr).then(function(retHttp) {
        var parsed = this._parseServerInfo(retHttp);
        if (!parsed) { // If that fails
          return Promise.reject("Failed to parse server info from HTTP");
        }
        return parsed;
      }.bind(this));
    }
    // Paired hosts must use HTTPS with the pinned certificate. Do not fall back to unauthenticated HTTP for server metadata.
    return this._openUrlWithTimeout('https://' + urlAddr + ':' + this.httpsPort + '/serverinfo?' + this._buildUidStr(), this.ppkstr).then(function(ret) {
      var parsed = this._parseServerInfo(ret);
      if (!parsed) { // If that fails
        console.warn('%c[utils.js, refreshServerInfoAtAddress]', 'color: gray;', 'Warning: Failed to parse server info from HTTPS. Please verify the host is reachable and re-pair the host if necessary!');
        return Promise.reject("Failed to parse server info from HTTPS");
      }
      return parsed;
    }.bind(this), function(error) {
      if (error == -100) { // GS_CERT_MISMATCH
        // Do not fall back to HTTP after a certificate mismatch. The endpoint must be re-paired before unauthenticated server metadata can be accepted.
        console.error('%c[utils.js, refreshServerInfoAtAddress]', 'color: gray;', 'Error: Certificate mismatch. Please re-pair the host!', this);
      }
      return Promise.reject(error);
    }.bind(this));
  },

  // Called every few seconds to poll the server for updated info
  pollServer: function(onComplete) {
    this._pollCompletionCallbacks.push(onComplete);
    if (this._pollCompletionCallbacks.length > 1) return;

    if (typeof hostPollingPausedForNetworkTest !== 'undefined' && hostPollingPausedForNetworkTest === true) {
      this._pollInProgress = false;
      var pausedCompletion;
      while ((pausedCompletion = this._pollCompletionCallbacks.pop())) pausedCompletion(this);
      return;
    }

    if (isInGame === true) {
      this._pollInProgress = false;
      var completion;
      while ((completion = this._pollCompletionCallbacks.pop())) completion(this);
      return;
    }

    this._pollInProgress = true;
    var finishPoll = function() {
      this._pollInProgress = false;
      var completion;
      while ((completion = this._pollCompletionCallbacks.pop())) completion(this);
    }.bind(this);

    this.selectServerAddress(function(successfulAddress) {
      var urlAddr = formatAddressForUrl(successfulAddress);
      this.address = successfulAddress;
      this._baseUrlHttps = 'https://' + urlAddr + ':' + this.httpsPort;
      this._baseUrlHttp = 'http://' + urlAddr + ':' + this.httpPort;

      if (this.paired) {
        if (this._pollCount === 0) updateMacAddress(this);

        // Refresh the selected host's app list periodically only while the Apps
        // grid is actually visible. Host polling must not enumerate apps in Hosts mode.
        if (this._pollCount++ % 10 === 1 &&
            window.api === this && $('#game-grid').is(':visible') &&
            !this._backgroundAppListRefreshInProgress) {
          this._backgroundAppListRefreshInProgress = true;
          this.getAppListWithCacheFlush(true).then(function(appList) {
            if (window.api === this && $('#game-grid').is(':visible') &&
                typeof window.reconcileVisibleAppGrid === 'function') {
              return window.reconcileVisibleAppGrid(this, appList);
            }
          }.bind(this)).catch(function(error) {
            console.warn('%c[utils.js, pollServer]', 'color: gray;', 'Background app-list refresh failed:', error);
          }).finally(function() {
            this._backgroundAppListRefreshInProgress = false;
          }.bind(this));
        }
      }

      this._consecutivePollFailures = 0;
      this.online = true;
      finishPoll();
    }.bind(this), function() {
      if (++this._consecutivePollFailures >= 2) {
        this.online = false;
        this._memCachedApplist = null;
      }
      finishPoll();
    }.bind(this));
  },

  // Initially pings the server to try and figure out if it's routable by any means
  selectServerAddress: function(onSuccess, onFailure) {
    // Build a deduplicated, validated list of candidate addresses to try in order.
    var seen = {};
    var candidates = [];

    var addCandidate = function(addr) {
      if (addr && !seen[addr]) { // skip empty strings AND duplicates
        // Skip localhost addresses (127.0.0.1, ::1, etc.) as they're not routable from the client
        if (addr === '127.0.0.1' || addr === '::1' || addr.startsWith('127.') || addr === 'localhost') {
          return;
        }
        seen[addr] = true;
        candidates.push(addr);
      }
    };

    addCandidate(this.address);

    // DNS hostnames are case-insensitive. Try both common local DNS suffixes.
    var normalizedHostname = (this.hostname || '').trim().toLowerCase();
    if (normalizedHostname) {
      var lanHostname = normalizedHostname.endsWith('.lan')
        ? normalizedHostname
        : normalizedHostname.replace(/\.local$/i, '') + '.lan';
      var localHostname = normalizedHostname.endsWith('.local')
        ? normalizedHostname
        : normalizedHostname.replace(/\.lan$/i, '') + '.local';
      addCandidate(lanHostname);
      addCandidate(localHostname);
    }

    addCandidate(this.localAddress);
    addCandidate(this.externalIP);
    addCandidate(this.userEnteredAddress);

    var tryNext = function(index) {
      if (index >= candidates.length) {
        console.error('%c[utils.js, selectServerAddress]', 'color: gray;', 'Error: Failed to contact the ' + this.hostname + '!', this);
        onFailure();
        return;
      }
      var addr = candidates[index];
      this.refreshServerInfoAtAddress(addr).then(function() {
        onSuccess(addr);
      }.bind(this), function() {
        tryNext.call(this, index + 1);
      }.bind(this));
    }.bind(this);

    tryNext(0);
  },

  toString: function() {
    var string = '';
    var privateValue = function(value, key) {
      if (typeof LOG_SHOW_PRIVATE_DATA !== 'undefined' && LOG_SHOW_PRIVATE_DATA) return value;
      return /^(?:externalIP|macAddress)$/i.test(key) ? '--- HIDDEN ---' : value;
    };
    string += 'host name: ' + privateValue(this.hostname, 'hostname') + '\r\n';
    string += 'host address: ' + privateValue(this.address, 'address') + '\r\n';
    string += 'local address: ' + privateValue(this.localAddress, 'localAddress') + '\r\n';
    string += 'external IP: ' + privateValue(this.externalIP, 'externalIP') + '\r\n';
    string += 'mac address: ' + privateValue(this.macAddress, 'macAddress') + '\r\n';
    string += 'https port: ' + this.httpsPort + '\r\n';
    string += 'http port: ' + this.httpPort + '\r\n';
    string += 'external port: ' + this.externalPort + '\r\n';
    string += 'client UID: ' + privateValue(this.clientUid) + '\r\n';
    string += 'server UID: ' + privateValue(this.serverUid) + '\r\n';
    string += 'is paired: ' + this.paired + '\r\n';
    string += 'is online: ' + this.online + '\r\n';
    string += 'number of apps: ' + this.numofapps + '\r\n';
    string += 'current game: ' + this.currentGame + '\r\n';
    string += 'app version: ' + this.appVersion + '\r\n';
    string += 'gfe version: ' + this.gfeVersion + '\r\n';
    string += 'server major version: ' + this.serverMajorVersion + '\r\n';
    string += 'server state: ' + this.serverState + '\r\n';
    string += 'nvidia server software: ' + this.isNvidiaServerSoftware + '\r\n';
    string += 'gpu type: ' + this.gputype + '\r\n';
    string += 'supported display modes: ' + '\r\n';

    for (var displayMode in this.supportedDisplayModes) {
      string += '\t' + displayMode + ': ' + this.supportedDisplayModes[displayMode] + '\r\n';
    }

    return string;
  },

  _parseServerInfo: function(xmlStr) {
    $xml = this._parseXML(xmlStr);
    $root = $xml.find('root');

    if ($root.attr('status_code') != 200) {
      return false;
    }

    if (this.serverUid != $root.find('uniqueid').text().trim() && this.serverUid != '') {
      // If we received a UUID that isn't the one we expected, fail
      return false;
    }

    // Retrieve the hostname and handle name validation
    var serverName = $root.find('hostname').text().trim();
    if (serverName != '') {
      // DNS names are case-insensitive; keep the hostname normalized for lookups and logs.
      this.hostname = serverName;
    } else {
      this.hostname = 'UNKNOWN';
    }

    // UUID is mandatory to determine which machine is responding
    this.serverUid = $root.find('uniqueid').text().trim();

    // Retrieve the local IP address and MAC address of the host
    this.localAddress = $root.find('LocalIP').text().trim();

    // Retrieve the MAC address of the host (required for Wake-on-LAN)
    var macAddr = $root.find('mac').text().trim();
    if (macAddr) {
      this.macAddress = macAddr;
    }

    // This is an extension which is not present in GFE. It is present for Sunshine to be able
    // to support dynamic HTTP WAN ports without requiring the user to manually enter the port.
    this.externalPort = parseInt($root.find('ExternalPort').text().trim(), 10);
    this.httpsPort = parseInt($root.find('HttpsPort').text().trim(), 10);

    // This is not present in newer GFE versions
    var externIP = $root.find('ExternalIP').text().trim();
    if (externIP) {
      // Don't overwrite the external IP we found via STUN
      this.externalIP = externIP;
    }

    // These are present in all supported GFE versions
    this.paired = $root.find('PairStatus').text().trim() == 1;
    this.appVersion = $root.find('appversion').text().trim();
    this.serverMajorVersion = parseInt(this.appVersion.substring(0, 1), 10);

    // This wasn't present on old GFE versions
    this.serverCodecModeSupport = parseInt($root.find('ServerCodecModeSupport').text().trim(), 10);

    try {
      // These aren't critical for functionality, and don't necessarily exist in older GFE versions
      this.gfeVersion = $root.find('GfeVersion').text().trim();
      this.gputype = $root.find('gputype').text().trim();
      this.numofapps = $root.find('numofapps').text().trim();
      // Now for the hard part: parsing the supported streaming
      $root.find('DisplayMode').each(function(index, value) { // For each resolution: FPS object
        var yres = parseInt($(value).find('Height').text());
        var xres = parseInt($(value).find('Width').text());
        var fps = parseInt($(value).find('RefreshRate').text());
        if (!this.supportedDisplayModes[yres + ':' + xres]) {
          this.supportedDisplayModes[yres + ':' + xres] = [];
        }
        if (!this.supportedDisplayModes[yres + ':' + xres].includes(fps)) {
          this.supportedDisplayModes[yres + ':' + xres].push(fps);
        }
      }.bind(this));
    } catch (err) {
      // We don't need this data, so no error handling necessary
    }

    var serverStatus = $root.find('state').text().trim();
    if (serverStatus) {
      this.serverState = serverStatus;
      // Detect GFE by its historical "MJOLNIR" codename, which was never used by any third-party server
      this.isNvidiaServerSoftware = serverStatus.includes('MJOLNIR');
    }

    // GFE 2.8 started keeping current game set to the last game played. As a result, it no longer
    // has the semantics that its name would indicate. To contain the effects of this change as much
    // as possible, we'll force the current game to zero if the server isn't in a streaming session.
    if (serverStatus.endsWith('_SERVER_BUSY')) {
      this.currentGame = parseInt($root.find('currentgame').text().trim(), 10);
    } else {
      this.currentGame = 0;
    }

    if (typeof DEBUG_MODE !== 'undefined' && DEBUG_MODE) {
      var displayModeCount = Object.keys(this.supportedDisplayModes).length;
      var serverType = this.isNvidiaServerSoftware ? 'NVIDIA GameStream' : 'Sunshine-compatible';
      var serverSummary = 'Host response parsed: ' + this.hostname +
        ' | ' + serverType +
        ' | app version: ' + (this.appVersion || 'unknown') +
        (this.gfeVersion ? ' | GFE version: ' + this.gfeVersion : '') +
        ' | paired: ' + (this.paired ? 'yes' : 'no') +
        ' | state: ' + (this.serverState || 'unknown') +
        ' | apps: ' + (this.numofapps || 'unknown') +
        ' | display modes: ' + displayModeCount;
      console.log('%c[utils.js, _parseServerInfo]', 'color: gray;', serverSummary);
    }

    return true;
  },

  getAppById: function(appId) {
    return this.getAppList().then(function(list) {
      var retApp = null;

      list.some(function(app) {
        if (app.id == appId) {
          retApp = app;
          return true;
        }
        return false;
      });

      return retApp;
    });
  },

  getAppByName: function(appName) {
    return this.getAppList().then(function(list) {
      var retApp = null;

      list.some(function(app) {
        if (app.title == appName) {
          retApp = app;
          return true;
        }
        return false;
      });

      return retApp;
    });
  },

  // Runs an indicative host-to-client download test using the host's existing app assets.
  // The first complete pass establishes the asset set; only subsequent downloads are measured.
  runNetworkTest: function(durationMs, onProgress, shouldCancel) {
    var self = this;
    var duration = Math.max(1000, Number(durationMs) || 30000);
    var appIds = [];
    var baselineIds = [];
    var totalBytes = 0;
    var successfulRequests = 0;
    var failedRequests = 0;
    var passRates = [];
    var passStartedAt = 0;
    var passBytes = 0;
    var passCount = 0;
    var responseTimeTotalMs = 0;
    var responseTimeSamples = 0;
    var startedAt = 0;
    var deadline = 0;
    var baselineBytes = 0;
    var baselineErrors = 0;

    var isCancelled = function() {
      return typeof shouldCancel === 'function' && shouldCancel();
    };

    var report = function(extra) {
      var elapsedMs = startedAt ? Math.max(1, performance.now() - startedAt) : 0;
      var result = {
        elapsedMs: elapsedMs,
        bytes: totalBytes,
        successfulRequests: successfulRequests,
        failedRequests: failedRequests,
        averageMbps: elapsedMs > 0 ? totalBytes * 8 / (elapsedMs * 1000) : 0,
        averageLatencyMs: responseTimeSamples > 0 ? responseTimeTotalMs / responseTimeSamples : null,
        minPassMbps: passRates.length ? Math.min.apply(Math, passRates) : 0,
        maxPassMbps: passRates.length ? Math.max.apply(Math, passRates) : 0,
        passCount: passCount
      };
      if (extra) Object.keys(extra).forEach(function(key) { result[key] = extra[key]; });
      if (typeof onProgress === 'function') onProgress(result);
      return result;
    };

    // Use the same one-shot HTTP request path as the rest of the application.
    var requestAsset = function(appId) {
      var url = self._baseUrlHttps + '/appasset?' + self._buildUidStr() +
        '&appid=' + encodeURIComponent(appId) + '&AssetType=2&AssetIdx=0';
      var requestStartedAt = performance.now();
      return sendMessage('openUrl', [url, self.ppkstr, true, 5000]).then(function(buffer) {
        var elapsedMs = Math.max(0, performance.now() - requestStartedAt);
        var byteLength = buffer && typeof buffer.byteLength === 'number'
          ? buffer.byteLength
          : (buffer && typeof buffer.length === 'number' ? buffer.length : 0);
        if (byteLength <= 0) throw new Error('Empty app asset response');
        return { byteLength: byteLength, elapsedMs: elapsedMs };
      }).catch(function(error) {
        if (!error || typeof error !== 'object') error = new Error(String(error));
        error.elapsedMs = Math.max(0, performance.now() - requestStartedAt);
        throw error;
      });
    };

    if (!self._baseUrlHttps || !self.ppkstr) {
      return Promise.reject(new Error('The host must be online and paired before running the network test.'));
    }

    return self.getAppListWithCacheFlush(true).then(function(apps) {
      appIds = (Array.isArray(apps) ? apps : []).map(function(app) {
        return Number(app && app.id);
      }).filter(function(id, index, ids) {
        return Number.isInteger(id) && id > 0 && ids.indexOf(id) === index;
      });
      // The temporary app-list objects are no longer needed. The shared app-list
      // cache is deliberately not populated by this request.
      if (Array.isArray(apps)) apps.length = 0;

      if (!appIds.length) throw new Error('The host did not return any applications to test.');

      var baselineIndex = 0;
      var downloadBaselineNext = function() {
        if (isCancelled() || baselineIndex >= appIds.length) return Promise.resolve();
        var appId = appIds[baselineIndex++];
        return requestAsset(appId).then(function(response) {
          baselineIds.push(appId);
          baselineBytes += response.byteLength;
        }, function(error) {
          baselineErrors++;
          console.warn('%c[utils.js, runNetworkTest]', 'color: gray;', 'Initial app asset download failed for app ID ' + appId + ':', error);
        }).then(downloadBaselineNext);
      };

      return downloadBaselineNext().then(function() {
        if (isCancelled()) {
          return report({
            completed: true,
            cancelled: true,
            measurementStarted: false,
            baselineBytes: baselineBytes,
            baselineAssetCount: baselineIds.length,
            baselineErrors: baselineErrors
          });
        }
        if (baselineErrors > 0 || !baselineIds.length) {
          throw new Error('The required data could not be retrieved from the host. The test has been aborted.');
        }

        // Start the timed measurement only after every baseline asset is available.
        startedAt = performance.now();
        deadline = startedAt + duration;
        passStartedAt = startedAt;
        report({
          started: true,
          measurementStarted: true,
          baselineBytes: baselineBytes,
          baselineAssetCount: baselineIds.length,
          baselineErrors: baselineErrors
        });

        var assetIndex = 0;
        var downloadMeasuredNext = function() {
          if (isCancelled() || performance.now() >= deadline) return Promise.resolve();
          var appId = baselineIds[assetIndex++];

          return requestAsset(appId).then(function(response) {
            totalBytes += response.byteLength;
            passBytes += response.byteLength;
            successfulRequests++;
            responseTimeTotalMs += response.elapsedMs;
            responseTimeSamples++;
          }, function(error) {
            failedRequests++;
            if (Number.isFinite(error.elapsedMs)) {
              responseTimeTotalMs += error.elapsedMs;
              responseTimeSamples++;
            }
            console.warn('%c[utils.js, runNetworkTest]', 'color: gray;', 'Measured app asset download failed for app ID ' + appId + ':', error);
          }).then(function() {
            if (assetIndex >= baselineIds.length) {
              var passNow = performance.now();
              var passElapsed = Math.max(1, passNow - passStartedAt);
              passRates.push(passBytes * 8 / (passElapsed * 1000));
              passCount++;
              passBytes = 0;
              passStartedAt = passNow;
              assetIndex = 0;
            }
            report({
              currentAsset: assetIndex,
              totalAssets: baselineIds.length,
              baselineBytes: baselineBytes,
              baselineAssetCount: baselineIds.length,
              baselineErrors: baselineErrors
            });
            return downloadMeasuredNext();
          });
        };

        return downloadMeasuredNext().then(function() {
          return report({
            completed: true,
            cancelled: isCancelled(),
            measurementStarted: true,
            baselineBytes: baselineBytes,
            baselineAssetCount: baselineIds.length,
            baselineErrors: baselineErrors
          });
        });
      });
    }).finally(function() {
        // Release all test-only collections and counters on success, cancellation,
        // or failure. No app-list or image data is persisted by this test.
        appIds.length = 0;
        baselineIds.length = 0;
        passRates.length = 0;
        totalBytes = 0;
        successfulRequests = 0;
        failedRequests = 0;
        responseTimeTotalMs = 0;
        responseTimeSamples = 0;
        passBytes = 0;
      });
  },

  getAppListWithCacheFlush: function(skipMemoryCache) {
    return sendMessage('openUrl', [
      this._baseUrlHttps + '/applist?' + this._buildUidStr(), this.ppkstr, false, 10000
    ]).catch(error => {
      throw error;
    }).then(function(ret) {
      var $xml = this._parseXML(ret);
      var $root = $xml.find('root');

      if ($root.attr('status_code') != 200) {
        var statusCode = $root.attr('status_code');
        console.error('%c[utils.js, getAppListWithCacheFlush]', 'color: gray;', 'Error: Failed to request app list: ', statusCode);
        throw new Error('The host rejected the app-list request (status ' + statusCode + ').');
      }

      var rootElement = $xml.find('root')[0];
      var appElements = rootElement.getElementsByTagName('App');
      var appList = [];

      for (var i = 0, len = appElements.length; i < len; i++) {
        appList.push({
          id: parseInt(appElements[i].getElementsByTagName('ID')[0].textContent.trim(), 10),
          title: appElements[i].getElementsByTagName('AppTitle')[0].textContent.trim(),
        });
      }

      if (skipMemoryCache !== true) this._memCachedApplist = appList;
      console.log('%c[utils.js, getAppListWithCacheFlush]', 'color: gray;', 'App list requested successfully.');

      return appList;
    }.bind(this));
  },

  getAppList: function() {
    if (this._memCachedApplist) {
      return new Promise(function(resolve, reject) {
        console.log('%c[utils.js, getAppList]', 'color: gray;', 'Returning memory-cached apps list.');
        resolve(this._memCachedApplist);
        return;
      }.bind(this));
    }

    return this.getAppListWithCacheFlush();
  },

  // Returns original PNG box art for the main app grid and generates a neutral,
  // age-appropriate 16:9 JPEG thumbnail for Smart Hub Preview. The thumbnail is
  // saved in Documents so the background service can serve it over local HTTP.
  getBoxArt: function(appId, forceRefresh) {
    return new Promise(function(resolve, reject) {
      // Store the original PNG box art in the private directory
      var boxArtDir = 'wgt-private/' + this.hostname;
      var boxArtFileName = 'boxart-' + appId + '.png';

      var self = this;
      
      var fetchBoxArt = function() {
        // Fetch the new box art from the network
        sendMessage('openUrl', [
          self._baseUrlHttps + '/appasset?' + self._buildUidStr() + '&appid=' + appId + '&AssetType=2&AssetIdx=0', self.ppkstr, true
        ]).then(function(boxArtBuffer) {
          // Convert the binary response into a Blob so it can be converted to a data URL
          var blob = new Blob([boxArtBuffer], { type: 'image/png' });
          var reader = new FileReader();

          // Convert the fetched PNG into a data URL for display and caching
          reader.onloadend = function() {
            var dataUrl = reader.result;
            console.log('%c[utils.js, getBoxArt]', 'color: gray;', 'Caching network-fetched box art: ', appId);

            // The original PNG must be cached successfully before this card is considered ready.
            try {
              tizen.filesystem.createDirectory(boxArtDir, true);
              var fileHandleWrite = tizen.filesystem.openFile(boxArtDir + '/' + boxArtFileName, 'w');
              try {
                fileHandleWrite.writeData(boxArtBuffer);
              } finally {
                fileHandleWrite.close();
              }
              console.log('%c[utils.js, getBoxArt]', 'color: gray;', 'Saved original PNG box art: ' + boxArtFileName);
            } catch (error) {
              console.error('%c[utils.js, getBoxArt]', 'color: gray;', 'Error: Failed to cache original box art in ' + boxArtDir + ' for app ID ' + appId + ': ' + error.message);
              reject(error);
              return;
            }

            // Generate and save the optimized JPEG preview box art asynchronously from network.
            // The original PNG box art can be returned immediately without waiting for preview generation.
            var previewPromise = self.generatePreviewImage(dataUrl, appId).then(function(previewDataUrl) {
              var saved = previewDataUrl ? self.savePreviewImage(appId, previewDataUrl) : false;
              setPreviewImageStatus(getSmartHubPreviewFileName(self.serverUid, appId), saved === true);
              return saved === true;
            }, function(error) {
              setPreviewImageStatus(getSmartHubPreviewFileName(self.serverUid, appId), false);
              console.warn('%c[utils.js, getBoxArt]', 'color: gray;', 'Warning: Failed to generate Smart Hub Preview thumbnail from network for app ID ' + appId + ': ' + error);
              return false;
            });

            if (!window.previewPromises) {
              window.previewPromises = [];
            }
            window.previewPromises.push(previewPromise);

            resolve(dataUrl);
          };

          reader.readAsDataURL(blob);
        }, function(error) {
          console.error('%c[utils.js, getBoxArt]', 'color: gray;', 'Error: Failed to retrieve original box art from network: ', error);
          reject(error);
        });
      };

      // Manual regeneration bypasses both local artwork caches for this host/app.
      // Normal calls retain the existing cache-first behavior.
      if (forceRefresh === true) {
        self.invalidateBoxArt(appId);
        fetchBoxArt();
        return;
      }

      // Try to load the cached original box art from private storage
      try {
        // Open the cached original PNG box art for reading
        var fileHandleRead = tizen.filesystem.openFile(boxArtDir + '/' + boxArtFileName, 'r');
        // Read the binary PNG data from the file (returns Blob)
        var fileContentInBlob = fileHandleRead.readBlob();
        // Close the file after the binary data has been read
        fileHandleRead.close();
        
        // Guard against empty/corrupt cached files
        if (!fileContentInBlob || fileContentInBlob.size === 0) {
          throw new Error('Cached original box art file is empty.');
        }

        var processBoxArt = function() {
          var reader = new FileReader();
          reader.onloadend = function() {
            var dataUrl = reader.result;
            console.log('%c[utils.js, getBoxArt]', 'color: gray;', 'Returning storage-cached box art: ', appId);

            // Check whether an optimized Smart Hub Preview has already been cached
            var previewFileName = getSmartHubPreviewFileName(self.serverUid, appId);
            var previewFilePath = 'documents/' + previewFileName;

            // Try to open the cached preview box art to determine whether it already exists
            try {
              // Open the cached preview file to check whether it already exists
              var previewFileHandle = tizen.filesystem.openFile(previewFilePath, 'r');
              previewFileHandle.close();
              setPreviewImageStatus(previewFileName, true);

              console.log('%c[utils.js, getBoxArt]', 'color: gray;', 'Smart Hub Preview box art file already cached: ' + previewFileName);
              // The preview already exists, so no additional processing is required
              resolve(dataUrl);
              return;
            } catch (previewReadError) {
              // The preview box art file does not exist, so generate it from the original box art
              console.log('%c[utils.js, getBoxArt]', 'color: gray;', 'Smart Hub Preview box art file not found, generating: ' + previewFileName);
            }

            // Generate and save the optimized JPEG preview box art asynchronously from storage.
            // The original PNG box art can be returned immediately without waiting for preview generation.
            var previewPromise = self.generatePreviewImage(dataUrl, appId).then(function(previewDataUrl) {
              var saved = previewDataUrl ? self.savePreviewImage(appId, previewDataUrl) : false;
              setPreviewImageStatus(getSmartHubPreviewFileName(self.serverUid, appId), saved === true);
              return saved === true;
            }, function(error) {
              setPreviewImageStatus(getSmartHubPreviewFileName(self.serverUid, appId), false);
              console.warn('%c[utils.js, getBoxArt]', 'color: gray;', 'Warning: Failed to generate Smart Hub Preview thumbnail from storage for app ID ' + appId + ': ' + error);
              return false;
            });

            if (!window.previewPromises) {
              window.previewPromises = [];
            }
            window.previewPromises.push(previewPromise);

            resolve(dataUrl);
          };
          
          // Ensure proper MIME type so the data URL is recognized as an image
          var typedBlob = new Blob([fileContentInBlob], { type: 'image/png' });
          reader.readAsDataURL(typedBlob);
        };

        // Sunshine's default box.png hash
        var sunshineDefaultBoxArtHash = 'd9164ebd069b5f735eb8efc557801778498da37f572ef70e3d35604739e6c613';
        
        if (window.crypto && window.crypto.subtle && window.crypto.subtle.digest) {
          var hashReader = new FileReader();
          hashReader.onloadend = function() {
            var buffer = hashReader.result;
            window.crypto.subtle.digest('SHA-256', buffer).then(function(hashBuffer) {
              var hashArray = Array.from(new Uint8Array(hashBuffer));
              var hashHex = hashArray.map(function(b) { 
                var hex = b.toString(16);
                return hex.length === 1 ? '0' + hex : hex;
              }).join('');
              
              if (hashHex === sunshineDefaultBoxArtHash) {
                console.log('%c[utils.js, getBoxArt]', 'color: gray;', 'Detected Sunshine default box art. Forcing redownload for app ID ' + appId);
                try {
                  tizen.filesystem.deleteFile(boxArtDir + '/' + boxArtFileName);
                } catch(error) {
                  console.error('%c[utils.js, getBoxArt]', 'color: gray;', 'Error: Failed to delete original box art file ' + boxArtFileName + ': ' + error.message);
                }
                var previewFileName = getSmartHubPreviewFileName(self.serverUid, appId);
                try {
                  tizen.filesystem.deleteFile('documents/' + previewFileName);
                } catch(error) {
                  console.warn('%c[utils.js, getBoxArt]', 'color: gray;', 'Warning: Failed to delete cached preview box art file ' + previewFileName + ': ' + error.message);
                }
                fetchBoxArt();
              } else {
                processBoxArt();
              }
            }).catch(function(err) {
              console.warn('%c[utils.js, getBoxArt]', 'color: gray;', 'Warning: Hash computation failed, proceeding with cached file', err);
              processBoxArt();
            });
          };
          hashReader.readAsArrayBuffer(fileContentInBlob);
        } else {
          // If crypto.subtle is not available, just process the cached file
          processBoxArt();
        }

      } catch (readError) {
        // The original PNG box art is not available locally, so fetch it from the host
        console.warn('%c[utils.js, getBoxArt]', 'color: gray;', 'Warning: Could not read cached box art from internal storage!', readError.message);
        fetchBoxArt();
      }
    }.bind(this));
  },

  // Remove one app's original and Smart Hub Preview artwork when validation fails.
  // The next app-list load will fetch the original image again from the host.
  invalidateBoxArt: function(appId) {
    var boxArtPath = 'wgt-private/' + this.hostname + '/boxart-' + appId + '.png';
    var previewFileName = getSmartHubPreviewFileName(this.serverUid, appId);
    var previewPath = 'documents/' + previewFileName;

    try {
      tizen.filesystem.deleteFile(boxArtPath);
      console.log('%c[utils.js, invalidateBoxArt]', 'color: gray;', 'Removed invalid cached box art: ' + boxArtPath);
    } catch (error) {
      console.warn('%c[utils.js, invalidateBoxArt]', 'color: gray;', 'Could not remove cached box art ' + boxArtPath + ': ' + error.message);
    }

    try {
      tizen.filesystem.deleteFile(previewPath);
      console.log('%c[utils.js, invalidateBoxArt]', 'color: gray;', 'Removed associated Preview image: ' + previewPath);
    } catch (error) {
      // The Preview file may not exist or may already have been removed.
    }

    if (window.previewImageStatus) {
      setPreviewImageStatus(previewFileName, false);
    }
  },

  // Clears cached box art and preview images from local storage.
  // Removes the private box art directory and preview files from the public documents directory.
  clearBoxArt: function() {
    return new Promise(function(resolve, reject) {
      var boxArtDir = 'wgt-private/' + this.hostname; // Private storage directory for original box art
      var previewBoxArtDir = 'documents'; // Public storage directory so the background service can read it

      // Delete the original box art directory from private storage
      try {
        tizen.filesystem.deleteDirectory(boxArtDir, true);
        console.log('%c[utils.js, clearBoxArt]', 'color: gray;', 'Cleared original box art files from ' + boxArtDir);
      } catch (error) {
        // The directory may not exist if no original box art has been cached
        console.error('%c[utils.js, clearBoxArt]', 'color: gray;', 'Error: Failed to clear original box art files from ' + boxArtDir + ': ' + error.message);
      }

      // Delete the preview box art images from public storage
      try {
        // List the contents of the public documents directory before removing cached preview files.
        // Tizen 5.0+ listDirectory() returns an array of DOMString filenames.
        tizen.filesystem.listDirectory(previewBoxArtDir, function(files) {
          var deleteCount = 0;

          // Check each entry for a cached preview box art image
          if (files && files.length > 0) {
            // Iterate through all files in the public documents directory
            for (var i = 0; i < files.length; i++) {
              // Safely check if the directory entry is a valid string
              if (files[i] && typeof files[i] === 'string') {
                var filename = files[i];
                // Check if the filename matches the patterns for cached preview box art images
                if ((filename.startsWith('boxart-') && filename.endsWith('.png')) || (filename.startsWith('preview-') && filename.endsWith('.jpg'))) {
                  try {
                    // Delete the matching cached preview box art files from public storage
                    tizen.filesystem.deleteFile(previewBoxArtDir + '/' + filename);
                    deleteCount++;
                  } catch(error) {
                    console.warn('%c[utils.js, clearBoxArt]', 'color: gray;', 'Warning: Failed to delete cached preview box art file ' + filename + ': ' + error.message);
                  }
                }
              }
            }
          }
          console.log('%c[utils.js, clearBoxArt]', 'color: gray;', 'Cleared ' + deleteCount + ' cached preview box art files from ' + previewBoxArtDir);
          resolve();
        }.bind(this), function(error) {
          console.warn('%c[utils.js, clearBoxArt]', 'color: gray;', 'Warning: Could not list documents directory to clear cached preview box art files: ' + error.message);
          resolve();
        });
      } catch (error) {
        console.error('%c[utils.js, clearBoxArt]', 'color: gray;', 'Error: Failed to clear cached preview box art files: ' + error.message);
        reject(error);
      }
    }.bind(this));
  },

  // Generates a 2:3 JPEG preview image from the original box art.
  // The image is progressively compressed and resized until it fits within the
  // maximum file size allowed for Smart Hub Preview, while preserving a minimum
  // image size for small source images.
  generatePreviewImage: function(dataUrl, appId) {
    return new Promise(function(resolve) {
      var MAX_FILE_SIZE = 350 * 1024;
      var MIN_QUALITY = 0.25;
      var QUALITY_STEP = 0.05;
      var SCALE_STEP = 0.9;
      var MIN_SCALE_WIDTH = 100;
      var MIN_SCALE_HEIGHT = 100;
      var TARGET_ASPECT_RATIO = 2 / 3;

      // Create an image element to decode the original box art
      var image = new Image();

      // Process the decoded image once it has finished loading
      image.onload = function() {
        var processingStartedAt = window.performance && typeof window.performance.now === 'function'
          ? window.performance.now() : Date.now();
        var getProcessingDuration = function() {
          var now = window.performance && typeof window.performance.now === 'function'
            ? window.performance.now() : Date.now();
          return Number((now - processingStartedAt).toFixed(2));
        };
        try {
          // Get the source image dimensions
          var sourceWidth = image.naturalWidth || image.width;
          var sourceHeight = image.naturalHeight || image.height;

          // Ensure the image has valid dimensions before processing
          if (!sourceWidth || !sourceHeight) {
            console.error('%c[utils.js, generatePreviewImage]', 'color: gray;', 'Invalid image dimensions for app ID ' + appId + ' (processingMs=' + getProcessingDuration() + ').');
            resolve(null);
            return;
          }

          // Center-crop the original box art to the required 2:3 tile ratio.
          var sourceX = 0;
          var sourceY = 0;
          var sourceCropWidth = sourceWidth;
          var sourceCropHeight = sourceHeight;
          var sourceAspectRatio = sourceWidth / sourceHeight;

          if (sourceAspectRatio > TARGET_ASPECT_RATIO) {
            sourceCropWidth = Math.round(sourceHeight * TARGET_ASPECT_RATIO);
            sourceX = Math.floor((sourceWidth - sourceCropWidth) / 2);
          } else if (sourceAspectRatio < TARGET_ASPECT_RATIO) {
            sourceCropHeight = Math.round(sourceWidth / TARGET_ASPECT_RATIO);
            sourceY = Math.floor((sourceHeight - sourceCropHeight) / 2);
          }

          var width = sourceCropWidth;
          var height = sourceCropHeight;

          // Create a canvas used to resize and convert the box art to JPEG
          var canvas = document.createElement('canvas');
          var context = canvas.getContext('2d');

          if (!context) {
            console.error('%c[utils.js, generatePreviewImage]', 'color: gray;', 'Unable to create canvas context for app ID ' + appId + ' (processingMs=' + getProcessingDuration() + ').');
            resolve(null);
            return;
          }

          // Try progressively smaller images until the file size limit is met
          while (true) {
            canvas.width = width;
            canvas.height = height;

            // Draw the centered 2:3 source crop at the current output dimensions
            context.drawImage(image, sourceX, sourceY, sourceCropWidth, sourceCropHeight, 0, 0, width, height);

            // Try reducing JPEG quality before reducing the image dimensions
            var quality = 0.85;

            // Try progressively lower quality levels until the file size limit is met
            while (quality >= MIN_QUALITY) {
              var jpegDataUrl = canvas.toDataURL('image/jpeg', quality);
              var base64Data = jpegDataUrl.split(',')[1];
              var fileSize = Math.floor(base64Data.length * 3 / 4); // Base64 represents 3 bytes per 4 characters

              // Return the first image that meets the file size limit
              if (fileSize <= MAX_FILE_SIZE) {
                console.log('%c[utils.js, generatePreviewImage]', 'color: gray;', 'Created preview image for app ID ' +
                appId + ': ' + Math.round(fileSize / 1024) + ' KB (' + width + 'x' + height + ', 2:3, quality ' + quality.toFixed(2) + ', processingMs=' + getProcessingDuration() + ')');
                resolve(jpegDataUrl);
                return;
              }

              // Lower the JPEG quality before attempting to reduce the image dimensions
              quality -= QUALITY_STEP;
            }

            // Stop shrinking once the minimum scaling dimensions have been reached.
            // The current dimensions have already been tested at all supported
            // quality levels before exiting.
            if (width <= MIN_SCALE_WIDTH || height <= MIN_SCALE_HEIGHT) {
              break;
            }

            // Quality reduction was not enough, so reduce the dimensions and try again
            width = Math.round(width * SCALE_STEP);
            height = Math.round(height * SCALE_STEP);
          }

          console.error('%c[utils.js, generatePreviewImage]', 'color: gray;', 'Error: Unable to create preview image within the size limit for app ID ' + appId + ' (processingMs=' + getProcessingDuration() + ').');
          resolve(null);
        } catch (error) {
          console.error('%c[utils.js, generatePreviewImage]', 'color: gray;', 'Error: Failed to generate preview image for app ID ' + appId + ' after ' + getProcessingDuration() + ' ms: ' + error.message);
          resolve(null);
        }
      };

      // Handle failures when the original box art cannot be decoded
      image.onerror = function() {
        console.error('%c[utils.js, generatePreviewImage]', 'color: gray;', 'Error: Failed to decode box art for app ID ' + appId);
        resolve(null);
      };

      // Start loading the original box art from the provided data URL
      image.src = dataUrl;
    });
  },

  // Saves the generated JPEG preview image to the public documents directory.
  // The data URL is converted to binary data before being written to local storage.
  savePreviewImage: function(appId, previewDataUrl) {
    var saveStartedAt = window.performance && typeof window.performance.now === 'function'
      ? window.performance.now() : Date.now();
    var getSaveDuration = function() {
      var now = window.performance && typeof window.performance.now === 'function'
        ? window.performance.now() : Date.now();
      return Number((now - saveStartedAt).toFixed(2));
    };
    try {
      // Build the filename and path used by the local HTTP server
      var filename = getSmartHubPreviewFileName(this.serverUid, appId);
      var filePath = 'documents/' + filename;

      // Extract the Base64 payload from the data URL and convert it to binary data
      var base64Payload = previewDataUrl.split(',')[1];
      var binaryStr = atob(base64Payload);
      var bytes = new Uint8Array(binaryStr.length);

      // Convert the binary string into a byte array for the Tizen file API
      for (var i = 0; i < binaryStr.length; i++) {
        bytes[i] = binaryStr.charCodeAt(i);
      }

      // Open the preview file for writing
      var fileHandle = tizen.filesystem.openFile(filePath, 'w');

      try {
        // Write the JPEG data to local storage
        fileHandle.writeData(bytes);
      } finally {
        // Always close the file handle, even if writing fails
        fileHandle.close();
      }

      console.log('%c[utils.js, savePreviewImage]', 'color: gray;', 'Saved preview image: ' + filePath + ' (' + Math.round(bytes.length / 1024) + ' KB, saveMs=' + getSaveDuration() + ')');
      return true;
    } catch (error) {
      console.warn('%c[utils.js, savePreviewImage]', 'color: gray;', 'Warning: Failed to save preview image after ' + getSaveDuration() + ' ms: ' + error.message);
      return false;
    }
  },

  launchApp: function(appId, mode, sops, rikey, rikeyid, enableHdr, localAudio, surroundAudioInfo, gamepadMask, continuousAudio) {
    var launchUrl = this._baseUrlHttps + '/launch?' + this._buildUidStr() + '&appid=' + appId + '&mode=' + mode +
      '&additionalStates=1&sops=' + sops + '&rikey=' + rikey + '&rikeyid=' + rikeyid + '&hdrMode=' + enableHdr +
      '&localAudioPlayMode=' + localAudio + '&surroundAudioInfo=' + surroundAudioInfo +
      '&remoteControllersBitmap=' + gamepadMask + '&gcmap=' + gamepadMask + (continuousAudio ? '&continuousAudio=1' : '');

    // Direct Smart Hub launches using WMP must perform /launch through the
    // native HTTP client, whose TLS identity was initialized by WMP httpInit().
    // Keep the existing WASM bridge for every other launch path.
    var useNativeWmpHttp = window._directSmartHubLaunch &&
      typeof window.getSelectedStreamingEngine === 'function' &&
      window.getSelectedStreamingEngine() === 'ESPLUSPLAYER' &&
      window.ESPlusPlayerTransport &&
      typeof window.ESPlusPlayerTransport.openUrl === 'function';

    return useNativeWmpHttp
      ? this._openUrlWithTimeout(launchUrl, this.ppkstr)
      : sendMessage('openUrl', [launchUrl, this.ppkstr, false]);
  },

  resumeApp: function(mode, sops, rikey, rikeyid, enableHdr, localAudio, surroundAudioInfo, gamepadMask, continuousAudio) {
    var resumeUrl = this._baseUrlHttps + '/resume?' + this._buildUidStr() + '&mode=' + mode +
      '&additionalStates=1&sops=' + sops + '&rikey=' + rikey + '&rikeyid=' + rikeyid + '&hdrMode=' + enableHdr +
      '&localAudioPlayMode=' + localAudio + '&surroundAudioInfo=' + surroundAudioInfo +
      '&remoteControllersBitmap=' + gamepadMask + '&gcmap=' + gamepadMask + (continuousAudio ? '&continuousAudio=1' : '');

    // Direct Smart Hub launches using WMP must perform /resume through the
    // native HTTP client, whose TLS identity was initialized by WMP httpInit().
    // Keep the existing WASM bridge for every other launch path.
    var useNativeWmpHttp = window._directSmartHubLaunch &&
      typeof window.getSelectedStreamingEngine === 'function' &&
      window.getSelectedStreamingEngine() === 'ESPLUSPLAYER' &&
      window.ESPlusPlayerTransport &&
      typeof window.ESPlusPlayerTransport.openUrl === 'function';

    return useNativeWmpHttp
      ? this._openUrlWithTimeout(resumeUrl, this.ppkstr)
      : sendMessage('openUrl', [resumeUrl, this.ppkstr, false]);
  },

  quitApp: function(onRequestDispatched, skipServerInfoRefresh) {
    var cancelUrl = this._baseUrlHttps + '/cancel?' + this._buildUidStr();

    // Direct Smart Hub launches using WMP must perform /cancel through the
    // native HTTP client. WASM is not initialized in this startup path.
    var useNativeWmpHttp = window._directSmartHubLaunch &&
      typeof window.getSelectedStreamingEngine === 'function' &&
      window.getSelectedStreamingEngine() === 'ESPLUSPLAYER' &&
      window.ESPlusPlayerTransport &&
      typeof window.ESPlusPlayerTransport.openUrl === 'function';

    var quitRequest;
    if (useNativeWmpHttp) {
      quitRequest = this._openUrlWithTimeout(cancelUrl, this.ppkstr, onRequestDispatched);
    } else {
      quitRequest = sendMessage('openUrl', [cancelUrl, this.ppkstr, false]);
      if (typeof onRequestDispatched === 'function') {
        try {
          onRequestDispatched();
        } catch (dispatchCallbackError) {
          console.warn('%c[utils.js, quitApp]', 'color: gray;', 'Request-dispatched callback failed:', dispatchCallbackError);
        }
      }
    }

    if (skipServerInfoRefresh === true) {
      return quitRequest;
    }

    // Refresh server info only after the cancellation request has completed.
    return quitRequest.then(function() {
      return this.refreshServerInfo();
    }.bind(this));
  },

  updateExternalAddressIP4: function() {
    console.log('%c[utils.js, updateExternalAddressIP4]', 'color: gray;', 'Looking for the external IPv4 address of ' + this.hostname + '...');
    return sendMessage('STUN', []).then(function(addr) {
      if (addr) {
        this.externalIP = addr;
        console.log('%c[utils.js, updateExternalAddressIP4]', 'color: gray;', 'External IPv4 address of ' + this.hostname + ' is ' + this.externalIP);
      } else {
        console.error('%c[utils.js, updateExternalAddressIP4]', 'color: gray;', 'Error: External IPv4 address lookup failed!');
      }
    }.bind(this))
  },

  pair: function(randomNumber) {
    return this.refreshServerInfo().then(function() {
      if (this.paired && this.ppkstr) {
        return true;
      }
      return sendMessage('pair', [
        this.serverMajorVersion.toString(), this.address, this.httpPort, randomNumber, this.getUid()
      ]).then(function(ppkstr) {
        this.ppkstr = ppkstr;
        return sendMessage('openUrl', [
          this._baseUrlHttps + '/pair?uniqueid=' + this.getUid() + '&devicename=roth&updateState=1&phrase=pairchallenge', this.ppkstr, false, 5000
        ]).catch(function(error) {
          throw error;
        }.bind(this)).then(function(ret) {
          $xml = this._parseXML(ret);
          this.paired = $xml.find('paired').html() == '1';
          return this.paired;
        }.bind(this));
      }.bind(this));
    }.bind(this));
  },

  sendWOL: function() {
    return sendMessage('wakeOnLan', [this.macAddress]);
  },

  _buildUidStr: function() {
    return 'uniqueid=' + this.getUid() + '&uuid=' + guuid();
  },

  _parseXML: function(xmlData) {
    return $($.parseXML(xmlData.toString()));
  },
};
