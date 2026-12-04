/**
 * Samsung Smart Hub Preview background service.
 * Receives preview payloads through AppControl and publishes them through
 * Samsung's Preview API. The local HTTP server serves tile artwork.
 */
/* global tizen, webapis, module, global */

var webapis = (typeof global !== 'undefined' && global.webapis) || null;
var loadError = '';
if (!webapis) {
  try {
    webapis = require('$WEBAPIS/webapis/webapis.js');
  } catch (e) {
    loadError = 'webapis: ' + e.message;
  }
}

var fs = null;
try {
  fs = require('fs');
} catch (e) {
  console.error('%c[service.js]', 'color: gray;', '[SmartHub Service] fs module is not available: ' + e.message);
}

var http = null;
try {
  http = require('http');
} catch (e) {
  console.error('%c[service.js]', 'color: gray;', '[SmartHub Service] http module is not available: ' + e.message);
}

var tvIp = '127.0.0.1';
var localServer = null;
var localServerStartPromise = null;
// Keep only routes referenced by the currently published Preview payload.
// The publisher limits the payload to SMART_HUB_MAX_TILES, so this map stays bounded.
var routeMap = Object.create(null);

// Serialize Preview API publications. Keep only the newest waiting payload.
var previewPublicationInProgress = false;
var pendingPreviewPublication = null;

var SERVICE_DEBUG_MODE = false;
var serviceLogPath = '/home/owner/apps_rw/MoonLightS/data/preview-service.log';
var serviceLogFallbackPath = 'documents/preview-service.log';
var activeServiceLogPath = null;
var serviceLogError = '';

function writeServiceLog(path, mode, line) {
  var file = tizen.filesystem.openFile(path, mode, true);
  try {
    if (line) file.writeString(line + '\n');
  } finally {
    file.close();
  }
}

function initializeServiceLog() {
  if (!SERVICE_DEBUG_MODE) return;
  try {
    writeServiceLog(serviceLogPath, 'w', '');
    activeServiceLogPath = serviceLogPath;
  } catch (primaryError) {
    serviceLogError = 'Primary log path unavailable (' + serviceLogPath + '): ' + primaryError.message;
    try {
      writeServiceLog(serviceLogFallbackPath, 'w', '');
      activeServiceLogPath = serviceLogFallbackPath;
      writeServiceLog(activeServiceLogPath, 'a', serviceLogError);
    } catch (fallbackError) {
      serviceLogError += '; fallback log path unavailable (' + serviceLogFallbackPath + '): ' + fallbackError.message;
    }
  }
}

function log(message) {
  var line = new Date().toISOString() + ' [SmartHub Service] ' + message;
  console.log(line);
  if (!SERVICE_DEBUG_MODE) return;

  if (!activeServiceLogPath) {
    try {
      writeServiceLog(serviceLogPath, 'a', line);
      activeServiceLogPath = serviceLogPath;
      return;
    } catch (primaryError) {
      serviceLogError = 'Primary log path unavailable (' + serviceLogPath + '): ' + primaryError.message;
      try {
        writeServiceLog(serviceLogFallbackPath, 'a', serviceLogError + '\n' + line);
        activeServiceLogPath = serviceLogFallbackPath;
        return;
      } catch (fallbackError) {
        serviceLogError += '; fallback log path unavailable (' + serviceLogFallbackPath + '): ' + fallbackError.message;
        return;
      }
    }
  }

  try {
    writeServiceLog(activeServiceLogPath, 'a', line);
  } catch (writeError) {
    var failedPath = activeServiceLogPath;
    activeServiceLogPath = null;
    serviceLogError = 'Could not append to ' + failedPath + ': ' + writeError.message;
    try {
      writeServiceLog(serviceLogFallbackPath, 'a', serviceLogError + '\n' + line);
      activeServiceLogPath = serviceLogFallbackPath;
    } catch (fallbackError) {
      serviceLogError += '; fallback log path unavailable (' + serviceLogFallbackPath + '): ' + fallbackError.message;
    }
  }
}

function finish(req, status, shouldExit, requestId) {
  try {
    if (req) {
      var replyData = [new tizen.ApplicationControlData('status', [status])];
      if (requestId) replyData.push(new tizen.ApplicationControlData('requestId', [requestId]));
      log('Replying to AppControl: status=' + status + (requestId ? ', requestId=' + requestId : ''));
      req.replyResult(replyData);
    } else {
      log('Cannot reply to AppControl because no request handle is available: ' + status);
    }
  } catch (e) {
    log('Could not reply to AppControl: ' + e.message + (requestId ? ', requestId=' + requestId : ''));
  }
  if (shouldExit !== false) {
    setTimeout(function() {
      // A malformed/irrelevant request must not terminate the service while
      // a valid publication is active or waiting in the queue.
      if (previewPublicationInProgress || pendingPreviewPublication) return;
      try { tizen.application.getCurrentApplication().exit(); } catch (e) {}
    }, 500);
  }
}

/**
 * Processes incoming app control data to extract and set preview data.
 */
function startLocalServer() {
  if (!http) return Promise.reject(new Error('http module is not available'));
  if (!fs) return Promise.reject(new Error('fs module is not available'));
  if (localServer && localServer.listening) return Promise.resolve();
  if (localServerStartPromise) return localServerStartPromise;

  localServerStartPromise = new Promise(function(resolve, reject) {
    try {
      localServer = http.createServer(function(req, res) {
        var route = require('url').parse(req.url).pathname;
        log('Local HTTP server received request for: ' + route);
        if (routeMap[route]) {
          try {
            var binaryData = fs.readFileSync(routeMap[route]);
            var contentType = route.toLowerCase().endsWith('.jpg') ? 'image/jpeg' : 'image/png';
            res.writeHead(200, {'Content-Type': contentType, 'Content-Length': binaryData.length});
            res.end(binaryData);
            log('Successfully served binary image for ' + route + ' | Size: ' + Math.round(binaryData.length / 1024) + ' KB');
          } catch (err) {
            log('Error reading binary image file for ' + route + ': ' + err.message);
            res.writeHead(404);
            res.end();
          }
          return;
        }

        // Fallback after a TV reboot, when the in-memory route map is empty.
        // Only accept a plain preview filename; never use request path segments on disk.
        var fallbackMatch = /^\/(preview-[A-Za-z0-9_-]+\.jpg)$/.exec(route || '');
        if (fallbackMatch) {
          var fallbackFileName = fallbackMatch[1];
          var fallbackPaths = [
            '/opt/usr/home/owner/content/Documents/' + fallbackFileName,
            '/home/owner/content/Documents/' + fallbackFileName
          ];
          for (var i = 0; i < fallbackPaths.length; i++) {
            try {
              var fallbackData = fs.readFileSync(fallbackPaths[i]);
              res.writeHead(200, {'Content-Type': 'image/jpeg', 'Content-Length': fallbackData.length});
              res.end(fallbackData);
              log('Successfully served fallback image: ' + fallbackFileName);
              return;
            } catch (fallbackErr) {
              log('Fallback image path unavailable: ' + fallbackErr.message);
            }
          }
        }
        log('Route not found: ' + route);
        res.writeHead(404);
        res.end();
      });

      var onListenError = function(err) {
        localServer = null;
        localServerStartPromise = null;
        reject(err);
      };
      localServer.once('error', onListenError);
      localServer.listen(8888, '0.0.0.0', function() {
        localServer.removeListener('error', onListenError);
        localServer.on('error', function(err) {
          log('Local HTTP server error: ' + err.message);
          localServer = null;
          localServerStartPromise = null;
        });
        localServer.on('close', function() {
          localServer = null;
          localServerStartPromise = null;
          log('Local HTTP server closed.');
        });
        log('Local HTTP server listening on port 8888 (TV IP: ' + tvIp + ')');
        resolve();
      });
    } catch (err) {
      localServer = null;
      localServerStartPromise = null;
      reject(err);
    }
  });
  return localServerStartPromise;
}

/**
 * Completes one publication and advances the queue.
 * A failed publication does not prevent the newest waiting payload from running.
 */
function completePreviewPublication(job, status, succeeded) {
  if (succeeded) {
    // Keep serving the previous routes until Samsung accepts the new payload.
    routeMap = job.nextRouteMap;
    log('Preview set successfully. Service remains alive to serve HTTP requests.');
  }

  finish(job.req, status, false, job.requestId);
  previewPublicationInProgress = false;
  processNextPreviewPublication();
}

/**
 * Runs at most one Samsung Preview API call at a time.
 */
function processNextPreviewPublication() {
  if (previewPublicationInProgress || !pendingPreviewPublication) return;

  var job = pendingPreviewPublication;
  pendingPreviewPublication = null;
  previewPublicationInProgress = true;

  var publishPreview = function() {
    try {
      webapis.preview.setPreviewData(JSON.stringify(job.previewData), function() {
        completePreviewPublication(job, 'ok', true);
      }, function(error) {
        var message = error && error.message ? error.message : String(error || 'unknown error');
        log('Preview data setting failed: ' + message);
        completePreviewPublication(job, 'preview API failed: ' + message, false);
      });
    } catch (apiError) {
      var message = apiError && apiError.message ? apiError.message : String(apiError);
      log('Preview API threw an exception: ' + message);
      completePreviewPublication(job, 'preview API exception: ' + message, false);
    }
  };

  // Only local artwork requires the HTTP server.
  if (job.hasLocalImageRoutes) {
    startLocalServer().then(publishPreview, function(serverError) {
      var message = serverError && serverError.message ? serverError.message : String(serverError);
      log('Could not start local HTTP server: ' + message);
      completePreviewPublication(job, 'HTTP server failed: ' + message, false);
    });
  } else {
    publishPreview();
  }
}

/**
 * Enqueues a publication. If another payload is already waiting, replace it:
 * Smart Hub only needs the latest state, not obsolete intermediate states.
 */
function enqueuePreviewPublication(job) {
  if (pendingPreviewPublication) {
    var supersededJob = pendingPreviewPublication;
    log('Replacing queued Preview request' + (supersededJob.requestId ? ' requestId=' + supersededJob.requestId : '') + ' with a newer request.');
    finish(supersededJob.req, 'superseded by a newer preview request', false, supersededJob.requestId);
  }

  pendingPreviewPublication = job;
  processNextPreviewPublication();
}

function handleDataInRequest() {
  var req = null;
  var requestId = null;
  try {
    req = tizen.application.getCurrentApplication().getRequestedAppControl();
    if (!req || !req.appControl || !req.appControl.data) {
      log('No AppControl data received.');
      finish(req, 'nothing to process', true, requestId);
      return;
    }

    var previewJson = null;
    req.appControl.data.forEach(function(entry) {
      if (entry.key === 'preview' || entry.key === 'Preview') previewJson = entry.value && entry.value[0];
      if (entry.key === 'requestId') requestId = entry.value && entry.value[0];
    });
    log('Processing AppControl request' + (requestId ? ' requestId=' + requestId : '') + '.');
    if (!previewJson) {
      finish(req, 'nothing to publish', true, requestId);
      return;
    }
    if (!webapis || !webapis.preview || typeof webapis.preview.setPreviewData !== 'function') {
      finish(req, 'preview API unavailable' + (loadError ? ': ' + loadError : ''), true, requestId);
      return;
    }

    var parsedPreviewData = JSON.parse(previewJson);
    if (!parsedPreviewData || !Array.isArray(parsedPreviewData.sections)) {
      finish(req, 'invalid preview payload', true, requestId);
      return;
    }
    log('Preview data received. Size: ' + previewJson.length + ' bytes');

    var hasLocalImageRoutes = false;
    var nextRouteMap = Object.create(null);
    parsedPreviewData.sections.forEach(function(section) {
      if (!section || !Array.isArray(section.tiles)) return;
      section.tiles.forEach(function(tile) {
        if (!tile || !tile.image_url || !tile.txtPath) return;
        var parsedUrl = require('url').parse(tile.image_url);
        var route = parsedUrl.pathname;
        if (!route) return;
        hasLocalImageRoutes = true;
        nextRouteMap[route] = tile.txtPath;

        if (tvIp === '127.0.0.1' && webapis.network && typeof webapis.network.getIp === 'function') {
          try {
            var detectedIp = webapis.network.getIp();
            if (detectedIp) tvIp = detectedIp;
          } catch (netErr) {
            log('Failed to get TV IP: ' + netErr.message);
          }
        }
        tile.image_url = tile.image_url.replace('127.0.0.1', tvIp);
        delete tile.txtPath;
      });
    });

    enqueuePreviewPublication({
      req: req,
      requestId: requestId,
      previewData: parsedPreviewData,
      nextRouteMap: nextRouteMap,
      hasLocalImageRoutes: hasLocalImageRoutes
    });
  } catch (e) {
    log('Error handling AppControl request: ' + e.message);
    finish(req, 'exception: ' + e.message, true, requestId);
  }
}

module.exports.onStart = function() {
  initializeServiceLog();
  log('Service started.');
};

module.exports.onRequest = function() {
  log('AppControl request received.');
  handleDataInRequest();
};

module.exports.onStop = function() {
  log('Service stopping...');
};

module.exports.onExit = function() {
  log('Service exiting...');
};
