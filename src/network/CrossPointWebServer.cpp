#include "CrossPointWebServer.h"

#include <ArduinoJson.h>
#include <FsHelpers.h>
#include <HalGPIO.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>
#include <esp_efuse.h>
#include <esp_efuse_table.h>
#include <fcntl.h>
#include <lwip/sockets.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>

#include "CrossPointSettings.h"
#include "FontInstaller.h"
#include "SdCardFontSystem.h"
#include "SettingsList.h"
#include "WebDAVHandler.h"
#include "WifiCredentialStore.h"
#include "html/FilesPageHtml.generated.h"
#include "html/FontsPageHtml.generated.h"
#include "html/HomePageHtml.generated.h"
#include "html/SettingsPageHtml.generated.h"
#include "html/js/jszip_minJs.generated.h"
#include "util/BookCacheUtils.h"
#include "util/DeviceId.h"
#include "util/KeyStore.h"
#include "util/TaskWatchdog.h"
#include "util/UrlUtils.h"

namespace {
// Arduino's WebServer keeps the parsed request arguments allocated until the
// NEXT request is parsed (Parsing.cpp:301-324 deletes and reallocates
// _currentArgs at the head of _parseArguments), so between requests the heap
// still holds the previous one. For a JSON POST that includes the entire
// "plain" body. Exposing a narrowly scoped release lets us drop it as soon as
// the handler has returned, instead of retaining it across the idle period
// where WebDAV transfers and SD reads are competing for the same heap.
//
// Releasing early is safe: every WebServer delete path null-checks the pointer
// first, and every accessor is bounded by the counts we zero here.
//
// SIMULATOR: the host shim's WebServer (crosspoint-simulator/src/WebServer.h)
// is an independent class that shares only the public API — it has no
// _currentArgs/_postArgs to release, and referring to them does not compile.
// The shim owns its own request storage, so there is nothing to free here and
// the subclass degrades to a plain pass-through.
class CrossPointHttpServer final : public WebServer {
 public:
  explicit CrossPointHttpServer(uint16_t port) : WebServer(port) {}

  void releaseRequestArguments() {
#ifndef SIMULATOR
    if (_currentArgs) {
      delete[] _currentArgs;
      _currentArgs = nullptr;
    }
    _currentArgCount = 0;

    if (_postArgs) {
      delete[] _postArgs;
      _postArgs = nullptr;
    }
    _postArgsLen = 0;
#endif
  }
};

void releaseRequestArguments(WebServer* server) {
  static_cast<CrossPointHttpServer*>(server)->releaseRequestArguments();
}

// Folders/files to hide from the web interface file browser
// Note: Items starting with "." are automatically hidden
constexpr const char* HIDDEN_ITEMS[] = {"System Volume Information", "XTCache"};
constexpr uint16_t UDP_PORTS[] = {54982, 48123, 39001, 44044, 59678};
constexpr uint16_t LOCAL_UDP_PORT = 8134;

// Static pointer for WebSocket callback (WebSocketsServer requires C-style callback)
CrossPointWebServer* wsInstance = nullptr;

// WebSocket upload state
HalFile wsUploadFile;
String wsUploadFileName;
String wsUploadPath;
size_t wsUploadSize = 0;
size_t wsUploadReceived = 0;
unsigned long wsUploadStartTime = 0;
bool wsUploadInProgress = false;
uint8_t wsUploadClientNum = 255;  // 255 = no active upload client
// When the active upload last had data written (or was opened). See
// WS_UPLOAD_STALL_MS.
unsigned long wsUploadLastDataAt = 0;
size_t wsLastProgressSent = 0;
String wsLastCompleteName;
size_t wsLastCompleteSize = 0;
unsigned long wsLastCompleteAt = 0;
// millis() of each client's last event, 0 for a free slot (upstream 2ec01c966).
static uint32_t wsLastActivity[WEBSOCKETS_SERVER_CLIENT_MAX] = {};

// Only two WebSocket slots since 2ec01c966 (platformio.ini), so a client that
// connects and then vanishes (phone asleep, Wi-Fi lost) or never sends START
// would hold one until TCP gives up. Clients send START right after connecting
// and data without pause, so close one that has sent nothing for two minutes;
// a browser runs timers in a hidden tab only once a minute. A ping heartbeat
// would not do: the Calibre plugin does not answer pings while it uploads. An
// upload that stalls is ended sooner by WS_UPLOAD_STALL_MS.
static constexpr uint32_t WS_IDLE_TIMEOUT_MS = 120000;

static void closeIdleWsClients(WebSocketsServer& ws) {
  const uint32_t now = millis();
  for (uint8_t i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++) {
    if (wsLastActivity[i] == 0) {
      // Time a new client from its first sight, so one that never finishes the
      // handshake (and so never raises an event) is closed too.
      if (ws.clientIsConnected(i)) wsLastActivity[i] = now;
    } else if (now - wsLastActivity[i] > WS_IDLE_TIMEOUT_MS && ws.clientIsConnected(i)) {
      LOG_INF("WS", "Client %u sent nothing for %u s, closing it", i, (unsigned)(WS_IDLE_TIMEOUT_MS / 1000));
      ws.disconnect(i);  // Its DISCONNECTED event frees the slot's time
    }
  }
}

// A WebSocket upload that gets no data for this long is given up on: the
// partial file is removed and its name is free again. A page whose script
// died mid-upload, or a phone browser suspended with the tab open, keeps its
// socket, and the device's WebSocket library never times out an established
// connection. Until this existed, the half-written file stayed open for as
// long as that tab did, and its name was refused on every other route: WebDAV
// PUT (curl -T), POST /upload (curl -F) and DELETE, plus every other page's
// START (review 2026-11-27, R-01). A healthy upload sends 4 KB frames back to
// back, so thirty silent seconds is not a slow link.
constexpr unsigned long WS_UPLOAD_STALL_MS = 30000;

unsigned long wsUploadStallMs() {
#ifdef SIMULATOR
  // A host test cannot wait out thirty seconds per case.
  static const unsigned long overrideMs = [] {
    const char* text = std::getenv("CROSSPOINT_SIM_WS_STALL_MS");
    const long value = text ? std::atol(text) : 0;
    return value > 0 ? static_cast<unsigned long>(value) : 0UL;
  }();
  if (overrideMs > 0) return overrideMs;
#endif
  return WS_UPLOAD_STALL_MS;
}

String normalizeWebPath(const String& inputPath) {
  if (inputPath.isEmpty() || inputPath == "/") {
    return "/";
  }
  std::string normalized = FsHelpers::normalisePath(inputPath.c_str());
  String result = normalized.c_str();
  if (result.isEmpty()) {
    return "/";
  }
  if (!result.startsWith("/")) {
    result = "/" + result;
  }
  if (result.length() > 1 && result.endsWith("/")) {
    result = result.substring(0, result.length() - 1);
  }
  return result;
}

bool isProtectedItemName(const String& name) {
  // As the card reads it, so " .crosspoint" and "XTCache." are refused too
  // (F-07). The untrimmed test stays for a name of nothing but dots.
  const std::string_view stored = FsHelpers::cardName({name.c_str(), name.length()});
  if (name.startsWith(".") || (!stored.empty() && stored.front() == '.')) {
    return true;
  }
  for (const auto* item : HIDDEN_ITEMS) {
    if (stored == item) {
      return true;
    }
  }
  return false;
}

// Every component, not only the last. The listing hides dot entries and
// HIDDEN_ITEMS, but each handler refused them by the final name alone, so
// /download?path=/.crosspoint/wifi.json served the saved Wi-Fi passwords
// (adversarial review 2026-11-08). This HTTP API never shows dot-paths, so
// refusing them here removes nothing from the page. WebDAV mirrors them on
// purpose (WebDAVHandler::isProtectedPath); that is a separate decision.
bool isProtectedPath(const String& path) {
  int start = 0;
  while (start < static_cast<int>(path.length())) {
    if (path.charAt(start) == '/') {
      start++;
      continue;
    }
    int end = path.indexOf('/', start);
    if (end == -1) end = path.length();
    if (isProtectedItemName(path.substring(start, end))) return true;
    start = end + 1;
  }
  return false;
}

// GET /upload: an upload form that runs no script, for a browser with
// JavaScript off or a File Manager whose script does not run. B-080 was the
// second case: the page's script failed to parse for months and every upload
// through it was silently dead. This posts to the same POST /upload handler the
// page falls back to and `curl -F` uses, and it is a literal here rather than a
// file in html/ so it never passes through scripts/build_html.py, whose
// minifier is what broke the page.
//
// The folder field comes BEFORE the file input, and must stay there. Browsers
// send multipart parts in document order, and the device's parser hands the
// upload callback only the fields it has read so far (WebServer::arg() checks
// _postArgs while the file streams, Parsing.cpp _parseForm), so a folder field
// after the file would arrive too late and the file would land in "/".
constexpr char UPLOAD_FORM_HTML[] = R"(<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>CrossPoint Upload</title></head><body>
<h1>Upload a file</h1>
<form method="post" action="/upload" enctype="multipart/form-data">
<p><label>Folder on the card<br><input name="path" value="/" size="32"></label></p>
<p><input type="file" name="file" required></p>
<p><button type="submit">Upload</button></p>
</form>
<p>This page runs no script. The folder must already exist, and a file with the same name is not replaced.</p>
<p><a href="/files">File Manager</a></p>
</body></html>
)";

// Whether the request being parsed is a multipart form: the only kind that has
// a server->upload() to read. An upload callback is not called for file parts
// alone. arduino-esp32's WebServer also calls it for the body of every POST
// that is NOT multipart (Parsing.cpp "Parse raw": a route that has an upload
// callback is a raw handler too, FunctionRequestHandler::canRaw, and its raw()
// calls the same callback), once to start, once per buffer and once to end. No
// upload exists then and WebServer::upload() dereferences a null pointer: a
// load fault and a reboot, File Transfer gone, from
// `curl --data-binary @book.epub .../upload`, `curl -d x .../upload` or a bare
// `curl -X POST .../upload` (review 2026-11-27). So every upload callback asks
// this before it touches upload(). It is the parser's own test on the same
// header value (Content-Type is in collectHeaders), so it is true exactly when
// the parser took the form path. The parser still reads a refused body and
// drops it a buffer at a time, and the route's handler then answers for it.
// Costs one short String per callback, freed on return.
bool requestIsMultipart(WebServer& server) { return server.header("Content-Type").startsWith("multipart/"); }
}  // namespace

// File listing page template - now using generated headers:
// - HomePageHtml (from html/HomePage.html)
// - FilesPageHeaderHtml (from html/FilesPageHeader.html)
// - FilesPageFooterHtml (from html/FilesPageFooter.html)
CrossPointWebServer::CrossPointWebServer() {}

CrossPointWebServer::~CrossPointWebServer() { stop(); }

bool CrossPointWebServer::dropUploadIfCancelled() const {
  if (!uploadCancelCheck || !uploadCancelCheck()) return false;
  // WebServer's next read of the body then fails and it raises UPLOAD_FILE_ABORTED.
  server->client().stop();
  return true;
}

void CrossPointWebServer::begin() {
  if (running) {
    LOG_DBG("WEB", "Web server already running");
    return;
  }

  // Check if we have a valid network connection (either STA connected or AP mode)
  const wifi_mode_t wifiMode = WiFi.getMode();
  const bool isStaConnected = (wifiMode & WIFI_MODE_STA) && (WiFi.status() == WL_CONNECTED);
  const bool isInApMode = (wifiMode & WIFI_MODE_AP) && (WiFi.softAPgetStationNum() >= 0);  // AP is running

  if (!isStaConnected && !isInApMode) {
    LOG_DBG("WEB", "Cannot start webserver - no valid network (mode=%d, status=%d)", wifiMode, WiFi.status());
    return;
  }

  // Store AP mode flag for later use (e.g., in handleStatus)
  apMode = isInApMode;

  LOG_DBG("WEB", "[MEM] Free heap before begin: %d bytes", ESP.getFreeHeap());
  LOG_DBG("WEB", "Network mode: %s", apMode ? "AP" : "STA");

  LOG_DBG("WEB", "Creating web server on port %d...", port);
  // nothrow: bare new aborts on OOM under -fno-exceptions, and this allocation
  // happens right after the radio came up, which is the tightest the heap gets.
  // running stays false, so the activity reports a failed start instead.
  server = makeUniqueNoThrow<CrossPointHttpServer>(port);
  if (!server) {
    LOG_ERR("WEB", "OOM: web server on port %d", port);
    return;
  }

  // Disable WiFi sleep to improve responsiveness and prevent 'unreachable' errors.
  // This is critical for reliable web server operation on ESP32.
  WiFi.setSleep(false);
  // Default varies by ESP32 core version. The activity's loss-recovery loop
  // relies on driver retries during transient disconnects.
  WiFi.setAutoReconnect(true);

  // Note: WebServer class doesn't have setNoDelay() in the standard ESP32 library.
  // We rely on disabling WiFi sleep for responsiveness.

  LOG_DBG("WEB", "[MEM] Free heap after WebServer allocation: %d bytes", ESP.getFreeHeap());

  if (!server) {
    LOG_ERR("WEB", "Failed to create WebServer!");
    return;
  }

  // Add Access-Control-Allow-* headers to every response so web-based clients
  // and PWAs on other origins can use the HTTP API. Preflight OPTIONS requests
  // are answered in handleNotFound().
  server->enableCORS(true);

  // Redirect captive-portal checks to the home page so the OS opens it (see
  // https://en.wikipedia.org/wiki/Captive_portal#Detection; upstream 4042e4548).
  // This runs before the handlers because WebDAV claims every GET. Checks are
  // GET or HEAD; other methods are never redirected, as their body is already
  // handled by then. Host comes from the collected headers.
  if (apMode) {
    server->addMiddleware([](WebServer& s, Middleware::Callback next) {
      const bool check = s.method() == HTTP_GET || s.method() == HTTP_HEAD;
      if (!check || !UrlUtils::isForeignHost(s.header("Host").c_str())) return next();
      s.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/", true);
      s.send(302, "text/plain", "");
      return true;
    });
  }

  // Setup routes
  LOG_DBG("WEB", "Setting up routes...");
  server->on("/", HTTP_GET, [this] { handleRoot(); });
  server->on("/files", HTTP_GET, [this] { handleFileList(); });
  server->on("/js/jszip.min.js", HTTP_GET, [this] { handleJszip(); });

  server->on("/api/status", HTTP_GET, [this] { handleStatus(); });
  server->on("/api/files", HTTP_GET, [this] { handleFileListData(); });
  server->on("/download", HTTP_GET, [this] { handleDownload(); });

  // Upload endpoint with special handling for multipart form data
  server->on("/upload", HTTP_POST, [this] { handleUploadPost(upload); }, [this] { handleUpload(upload); });
  // The same upload as a plain form with no script (UPLOAD_FORM_HTML). Before
  // addHandler(davHandler) below, which otherwise claims every GET.
  server->on("/upload", HTTP_GET, [this] { handleUploadForm(); });

  // Create folder endpoint
  server->on("/mkdir", HTTP_POST, [this] { handleCreateFolder(); });

  // Rename file endpoint
  server->on("/rename", HTTP_POST, [this] { handleRename(); });

  // Move file endpoint
  server->on("/move", HTTP_POST, [this] { handleMove(); });

  // Delete file/folder endpoint
  server->on("/delete", HTTP_POST, [this] { handleDelete(); });

  // Settings endpoints
  server->on("/settings", HTTP_GET, [this] { handleSettingsPage(); });
  server->on("/api/settings", HTTP_GET, [this] { handleGetSettings(); });
  server->on("/api/settings", HTTP_POST, [this] { handlePostSettings(); });

  // Font management endpoints
  server->on("/fonts", HTTP_GET, [this] { handleFontsPage(); });
  server->on("/api/fonts", HTTP_GET, [this] { handleFontList(); });
  server->on("/api/fonts/upload", HTTP_POST, [this] { handleFontUpload(); }, [this] { handleFontUploadData(); });
  server->on("/api/fonts/delete", HTTP_POST, [this] { handleFontDelete(); });

  // Wi-Fi credential endpoints
  server->on("/api/wifi", HTTP_GET, [this] { handleGetWifiNetworks(); });
  server->on("/api/wifi", HTTP_POST, [this] { handlePostWifiNetwork(); });
  server->on("/api/wifi/delete", HTTP_POST, [this] { handleDeleteWifiNetwork(); });
  server->on("/api/keys", HTTP_GET, [this] { handleGetKeys(); });
  server->on("/api/keys", HTTP_POST, [this] { handlePostKeys(); });

  server->onNotFound([this] { handleNotFound(); });
  LOG_DBG("WEB", "[MEM] Free heap after route setup: %d bytes", ESP.getFreeHeap());

  // Collect WebDAV headers and register handler
  // If-None-Match is collected so the static-page handlers can answer conditional GETs with 304
  // Content-Type is collected for POST /api/keys, which takes JSON only.
  // Transfer-Encoding is collected so a chunked PUT can be refused (WebDAVHandler::raw).
  // Host for the captive-portal check (upstream 4042e4548).
  const char* collectedHeaders[] = {
      "Depth",         "Destination",  "Overwrite",         "If",  "Lock-Token", "Timeout",
      "If-None-Match", "Content-Type", "Transfer-Encoding", "Host"};
  server->collectHeaders(collectedHeaders, sizeof(collectedHeaders) / sizeof(collectedHeaders[0]));
  // Raw new (nothrow) on purpose: WebServer takes ownership and deletes it when
  // the server stops, so a unique_ptr here would double-free. Without WebDAV the
  // HTTP file transfer still works, so a failure is logged and skipped.
  auto* davHandler = new (std::nothrow) WebDAVHandler();
  if (davHandler) {
    server->addHandler(davHandler);
    LOG_DBG("WEB", "WebDAV handler initialized");
  } else {
    LOG_ERR("WEB", "OOM: WebDAV handler; HTTP transfer only");
  }

  server->begin();

  // Start WebSocket server for fast binary uploads
  LOG_DBG("WEB", "Starting WebSocket server on port %d...", wsPort);
  wsServer = makeUniqueNoThrow<WebSocketsServer>(wsPort);
  if (wsServer) {
    std::fill(std::begin(wsLastActivity), std::end(wsLastActivity), 0);
    wsInstance = const_cast<CrossPointWebServer*>(this);
    wsServer->begin();
    wsServer->onEvent(wsEventCallback);
    LOG_DBG("WEB", "WebSocket server started");
  } else {
    // Uploads fall back to the HTTP path, which is slower but complete. Losing
    // the fast binary channel is worth strictly more than aborting.
    LOG_ERR("WEB", "OOM: WebSocket server on port %d; uploads use HTTP", wsPort);
  }

  openDiscoverySocket();
  LOG_DBG("WEB", "Discovery UDP %s on port %d", discoverySocket >= 0 ? "enabled" : "failed", LOCAL_UDP_PORT);

  // Do not subscribe the serving task to the task watchdog. Arduino WebServer
  // permits five-second client and ACK waits, which can consume the entire
  // default watchdog window on a weak connection. The interrupt watchdog still
  // catches hard CPU lockups, matching the rest of the application lifecycle.

  running = true;

  LOG_DBG("WEB", "Web server started on port %d", port);
  // Show the correct IP based on network mode
  const String ipAddr = apMode ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
  LOG_DBG("WEB", "Access at http://%s/", ipAddr.c_str());
  LOG_DBG("WEB", "WebSocket at ws://%s:%d/", ipAddr.c_str(), wsPort);
  LOG_DBG("WEB", "[MEM] Free heap after server.begin(): %d bytes", ESP.getFreeHeap());
}

bool webUploadIsWriting(const char* path) {
  if (!wsUploadInProgress || !wsUploadFile || path == nullptr) return false;
  String target = wsUploadPath;
  if (!target.endsWith("/")) target += "/";
  target += wsUploadFileName;
  return FsHelpers::isSameOrInside(target.c_str(), path);
}

String webUploadLockMessage() {
  // Numbers through snprintf, not String(n): the host build's String takes
  // only a 16-bit number, and a byte count does not fit one.
  char progress[112];
  snprintf(progress, sizeof(progress), "%lu of %lu bytes, last data %lu s ago",
           static_cast<unsigned long>(wsUploadReceived), static_cast<unsigned long>(wsUploadSize),
           (millis() - wsUploadLastDataAt) / 1000UL);
  char release[32];
  snprintf(release, sizeof(release), "%lu s", wsUploadStallMs() / 1000UL);
  String message = "Locked: the File Transfer page is uploading \"";
  message += wsUploadFileName;
  message += "\" right now (";
  message += progress;
  message += "). The name is free again when that upload finishes, its tab closes, or it gets no data for ";
  message += release;
  message += ". Retry then, or upload under another name.";
  return message;
}

CreateFailure explainCreateFailure(const String& folder, const String& name) {
  const std::string nameProblem = FsHelpers::describeFatNameProblem(FsHelpers::checkFatName(name));
  if (!nameProblem.empty()) return {400, String(nameProblem.c_str())};
  if (!folder.isEmpty() && folder != "/") {
    if (!Storage.exists(folder.c_str())) {
      return {409, "Folder " + folder + " does not exist. Create it first, then upload"};
    }
    // A URL that runs on past a file name: curl -T x.epub http://host/books/y.epub/
    HalFile parent = Storage.open(folder.c_str());
    if (parent && !parent.isDirectory()) return {409, folder + " is a file, not a folder"};
  }
  return {500, "Could not create the file on the card (the card may be full or failing)"};
}

void CrossPointWebServer::abortWsUpload(const char* tag) {
  // Explicit close() required: file-scope global persists beyond function scope
  wsUploadFile.close();
  String filePath = wsUploadPath;
  if (!filePath.endsWith("/")) filePath += "/";
  filePath += wsUploadFileName;
  if (Storage.remove(filePath.c_str())) {
    LOG_DBG(tag, "Deleted incomplete upload: %s", filePath.c_str());
  } else {
    LOG_DBG(tag, "Failed to delete incomplete upload: %s", filePath.c_str());
  }
  wsUploadInProgress = false;
  wsUploadClientNum = 255;
  wsLastProgressSent = 0;
}

void CrossPointWebServer::stop() {
  if (!running || !server) {
    LOG_DBG("WEB", "stop() called but already stopped (running=%d, server=%p)", running, server.get());
    return;
  }

  LOG_DBG("WEB", "STOP INITIATED - setting running=false first");
  running = false;  // Set this FIRST to prevent handleClient from using server

  LOG_DBG("WEB", "[MEM] Free heap before stop: %d bytes", ESP.getFreeHeap());

  // Close any in-progress WebSocket upload and remove partial file
  if (wsUploadInProgress && wsUploadFile) {
    abortWsUpload("WEB");
  }

  // Stop WebSocket server
  if (wsServer) {
    LOG_DBG("WEB", "Stopping WebSocket server...");
    wsServer->close();
    wsServer.reset();
    wsInstance = nullptr;
    LOG_DBG("WEB", "WebSocket server stopped");
  }

  closeDiscoverySocket();

  // Brief delay to allow any in-flight handleClient() calls to complete
  delay(20);

  server->stop();
  LOG_DBG("WEB", "[MEM] Free heap after server->stop(): %d bytes", ESP.getFreeHeap());

  // Brief delay before deletion
  delay(10);

  server.reset();
  LOG_DBG("WEB", "Web server stopped and deleted");
  LOG_DBG("WEB", "[MEM] Free heap after delete server: %d bytes", ESP.getFreeHeap());

  // Note: Static upload variables (uploadFileName, uploadPath, uploadError) are declared
  // later in the file and will be cleared when they go out of scope or on next upload
  LOG_DBG("WEB", "[MEM] Free heap final: %d bytes", ESP.getFreeHeap());
}

void CrossPointWebServer::handleClient() {
  static unsigned long lastDebugPrint = 0;

  // Check running flag FIRST before accessing server
  if (!running) {
    return;
  }

  // Double-check server pointer is valid
  if (!server) {
    LOG_DBG("WEB", "WARNING: handleClient called with null server!");
    return;
  }

  // Print debug every 10 seconds to confirm handleClient is being called
  if (millis() - lastDebugPrint > 10000) {
    LOG_DBG("WEB", "handleClient active, server running on port %d", port);
    lastDebugPrint = millis();
  }

  server->handleClient();
  // The handler has returned, so the request's arguments are no longer
  // observable. Release them now rather than letting a JSON body stay resident
  // until the next request arrives.
  releaseRequestArguments(server.get());

  // Handle WebSocket events
  if (wsServer) {
    wsServer->loop();
    closeIdleWsClients(*wsServer);
  }

  // Give up on a WebSocket upload that has gone silent (WS_UPLOAD_STALL_MS).
  // After wsServer->loop(), never before it: when this task has itself been
  // held up (a long PUT, a panel wait), frames are waiting in the socket, and
  // the loop() above has just written one and moved the stamp.
  if (wsUploadInProgress && millis() - wsUploadLastDataAt >= wsUploadStallMs()) {
    const uint8_t client = wsUploadClientNum;
    LOG_ERR("WS", "Upload stalled, giving up: %s (%u of %u bytes, no data for %lu ms)", wsUploadFileName.c_str(),
            static_cast<unsigned>(wsUploadReceived), static_cast<unsigned>(wsUploadSize),
            millis() - wsUploadLastDataAt);
    abortWsUpload("WS");
    // The page, if its script still runs, shows this and stops sending.
    if (wsServer) {
      char notice[80];
      snprintf(notice, sizeof(notice), "ERROR:Upload stalled: no data for %lu s, partial file removed",
               wsUploadStallMs() / 1000UL);
      wsServer->sendTXT(client, static_cast<const char*>(notice));
    }
  }

  answerDiscovery();
}

// Discovery uses a plain socket (upstream 2ec01c966): NetworkUDP keeps a
// 1,460-byte send buffer while it is open, for a reply of a few dozen bytes.
void CrossPointWebServer::openDiscoverySocket() {
  if (discoverySocket >= 0) return;
  const int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) return;
  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(LOCAL_UDP_PORT);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
      fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK) < 0) {
    close(fd);
    return;
  }
  discoverySocket = fd;
}

void CrossPointWebServer::closeDiscoverySocket() {
  if (discoverySocket < 0) return;
  close(discoverySocket);
  discoverySocket = -1;
}

// Answers a "hello" broadcast with the device name and WebSocket port.
void CrossPointWebServer::answerDiscovery() const {
  if (discoverySocket < 0) return;
  char buffer[16];
  sockaddr_in from = {};
  socklen_t fromLen = sizeof(from);
  const int len =
      recvfrom(discoverySocket, buffer, sizeof(buffer) - 1, 0, reinterpret_cast<sockaddr*>(&from), &fromLen);
  if (len <= 0) return;
  buffer[len] = '\0';
  if (strcmp(buffer, "hello") != 0) return;
  const char* hostname = WiFi.getHostname();
  char message[96];
  const int messageLen = snprintf(message, sizeof(message), "crosspoint (on %s);%u",
                                  hostname && hostname[0] ? hostname : "crosspoint", static_cast<unsigned>(wsPort));
  if (messageLen <= 0) return;
  sendto(discoverySocket, message, std::min(static_cast<size_t>(messageLen), sizeof(message) - 1), 0,
         reinterpret_cast<sockaddr*>(&from), fromLen);
}

CrossPointWebServer::WsUploadStatus CrossPointWebServer::getWsUploadStatus() const {
  WsUploadStatus status;
  status.inProgress = wsUploadInProgress;
  status.received = wsUploadReceived;
  status.total = wsUploadSize;
  status.filename = wsUploadFileName.c_str();
  status.lastCompleteName = wsLastCompleteName.c_str();
  status.lastCompleteSize = wsLastCompleteSize;
  status.lastCompleteAt = wsLastCompleteAt;
  return status;
}

static void sendStaticContent(WebServer* server, const char* data, size_t len, const char* etag,
                              const char* contentType) {
  // Content is baked into flash at build time, so the ETag is stable for the
  // lifetime of a firmware image. Honor If-None-Match with a 304 so browsers
  // reuse their cache instead of re-downloading on every navigation.
  if (server->header("If-None-Match") == etag) {
    server->sendHeader("ETag", etag);
    server->sendHeader("Cache-Control", "no-cache");
    server->send(304);
    return;
  }
  server->sendHeader("Content-Encoding", "gzip");
  server->sendHeader("ETag", etag);
  // no-cache: the browser may cache, but must revalidate (conditional GET)
  // before reuse — this is what unlocks 304 responses.
  server->sendHeader("Cache-Control", "no-cache");
  server->send_P(200, contentType, data, len);
}

void CrossPointWebServer::handleRoot() const {
  sendStaticContent(server.get(), HomePageHtml, sizeof(HomePageHtml), HomePageHtmlETag, "text/html");
  LOG_DBG("WEB", "Served root page");
}

void CrossPointWebServer::handleJszip() const {
  sendStaticContent(server.get(), jszip_minJs, jszip_minJsCompressedSize, jszip_minJsETag, "application/javascript");
  LOG_DBG("WEB", "Served jszip.min.js");
}

void CrossPointWebServer::handleNotFound() const {
  // CORS preflight: routes are registered per-method, so OPTIONS requests land
  // here. The Access-Control-Allow-* headers are added by enableCORS().
  if (server->method() == HTTP_OPTIONS) {
    // Except for the key store: no other site's page may set or clear a key.
    // POST /api/keys takes JSON only, which a browser sends cross-site only
    // after a preflight, and this refuses that preflight (pass 3 of
    // docs/keys-and-paste-2026-11-26.md). The device's own page is same-origin
    // and never preflights.
    if (server->uri() == "/api/keys") {
      server->send(403, "text/plain", "");
      return;
    }
    server->send(204, "text/plain", "");
    return;
  }

  String message = "404 Not Found\n\n";
  message += "URI: " + server->uri() + "\n";
  server->send(404, "text/plain", message);
}

void CrossPointWebServer::handleStatus() const {
  // Get correct IP based on AP vs STA mode
  const String ipAddr = apMode ? WiFi.softAPIP().toString() : WiFi.localIP().toString();

  JsonDocument doc;
  doc["version"] = CROSSPOINT_VERSION;
  doc["ip"] = ipAddr;
  doc["mode"] = apMode ? "AP" : "STA";
  doc["rssi"] = apMode ? 0 : WiFi.RSSI();
  doc["freeHeap"] = ESP.getFreeHeap();
  doc["uptime"] = millis() / 1000;
  doc["device"] = gpio.deviceIsX3() ? "X3" : "X4";
  char deviceId[8];
  getDeviceIdHex(deviceId, sizeof(deviceId));
  doc["deviceId"] = deviceId;

  char snBuf[33] = {0};
  bool valid = false;
#if !CONFIG_IDF_TARGET_ESP32
  // Classic ESP32's efuse table has no USER_DATA block (C3/S3 only)
  if (esp_efuse_read_field_blob(ESP_EFUSE_USER_DATA, snBuf, 256) == ESP_OK) {
    valid = snBuf[0] != '\0' && snBuf[0] != (char)0xFF;
    for (int i = 0; i < 32 && snBuf[i] != '\0'; i++) {
      if (!std::isprint(static_cast<unsigned char>(snBuf[i]))) {
        valid = false;
        break;
      }
    }
  }
#endif

  if (valid) {
    doc["serial"] = snBuf;
  } else {
    doc["serial"] = "Not found";
  }

  String response;
  serializeJson(doc, response);
  server->send(200, "application/json", response);
}

void CrossPointWebServer::scanFiles(const char* path, const std::function<void(FileInfo)>& callback) const {
  HalFile root = Storage.open(path);
  if (!root) {
    LOG_DBG("WEB", "Failed to open directory: %s", path);
    return;
  }

  if (!root.isDirectory()) {
    LOG_DBG("WEB", "Not a directory: %s", path);
    root.close();
    return;
  }

  LOG_DBG("WEB", "Scanning files in: %s", path);

  HalFile file = root.openNextFile();
  char name[500];
  while (file) {
    file.getName(name, sizeof(name));
    auto fileName = String(name);

    // Skip hidden items (starting with "."). Was gated on
    // SETTINGS.showHiddenFiles, which had no row in SettingsList.h and so was
    // neither settable nor persisted — it could only ever be 0, which is this.
    // Removed 2026-08-04; behavior here is unchanged.
    bool shouldHide = fileName.startsWith(".");

    // Check against explicitly hidden items list
    if (!shouldHide) {
      for (const auto* item : HIDDEN_ITEMS) {
        if (fileName.equals(item)) {
          shouldHide = true;
          break;
        }
      }
    }

    if (!shouldHide) {
      FileInfo info;
      info.name = fileName;
      info.isDirectory = file.isDirectory();

      if (info.isDirectory) {
        info.size = 0;
        info.isEpub = false;
      } else {
        info.size = file.size();
        info.isEpub = isEpubFile(info.name);
      }

      callback(info);
    }

    file.close();
    yield();                          // Yield to allow WiFi and other tasks to process during long scans
    resetTaskWatchdogIfSubscribed();  // Reset watchdog to prevent timeout on large directories
    file = root.openNextFile();
  }
  root.close();
}

bool CrossPointWebServer::isEpubFile(const String& filename) const { return FsHelpers::hasEpubExtension(filename); }

void CrossPointWebServer::handleFileList() const {
  sendStaticContent(server.get(), FilesPageHtml, sizeof(FilesPageHtml), FilesPageHtmlETag, "text/html");
}

void CrossPointWebServer::handleFileListData() const {
  // Get current path from query string (default to root)
  String currentPath = "/";
  if (server->hasArg("path")) {
    currentPath = normalizeWebPath(server->arg("path"));
  }
  if (isProtectedPath(currentPath)) {
    server->send(403, "text/plain", "Cannot access protected items");
    return;
  }

  server->setContentLength(CONTENT_LENGTH_UNKNOWN);
  server->send(200, "application/json", "");
  server->sendContent("[");
  char output[512];
  constexpr size_t outputSize = sizeof(output);
  bool seenFirst = false;
  JsonDocument doc;

  scanFiles(currentPath.c_str(), [this, &output, &doc, seenFirst](const FileInfo& info) mutable {
    doc.clear();
    doc["name"] = info.name;
    doc["size"] = info.size;
    doc["isDirectory"] = info.isDirectory;
    doc["isEpub"] = info.isEpub;

    const size_t written = serializeJson(doc, output, outputSize);
    if (written >= outputSize) {
      // JSON output truncated; skip this entry to avoid sending malformed JSON
      LOG_DBG("WEB", "Skipping file entry with oversized JSON for name: %s", info.name.c_str());
      return;
    }

    if (seenFirst) {
      server->sendContent(",");
    } else {
      seenFirst = true;
    }
    server->sendContent(output);
  });
  server->sendContent("]");
  // End of streamed response, empty chunk to signal client
  server->sendContent("");
  LOG_DBG("WEB", "Served file listing page for path: %s", currentPath.c_str());
}

void CrossPointWebServer::handleDownload() const {
  if (!server->hasArg("path")) {
    server->send(400, "text/plain", "Missing path");
    return;
  }

  String itemPath = normalizeWebPath(server->arg("path"));
  if (itemPath.isEmpty() || itemPath == "/") {
    server->send(400, "text/plain", "Invalid path");
    return;
  }

  if (isProtectedPath(itemPath)) {
    server->send(403, "text/plain", "Cannot access system files");
    return;
  }

  if (!Storage.exists(itemPath.c_str())) {
    server->send(404, "text/plain", "Item not found");
    return;
  }

  HalFile file = Storage.open(itemPath.c_str());
  if (!file) {
    server->send(500, "text/plain", "Failed to open file");
    return;
  }
  if (file.isDirectory()) {
    file.close();
    server->send(400, "text/plain", "Path is a directory");
    return;
  }

  String contentType = "application/octet-stream";
  if (isEpubFile(itemPath)) {
    contentType = "application/epub+zip";
  }

  char nameBuf[128] = {0};
  String filename = "download";
  if (file.getName(nameBuf, sizeof(nameBuf))) {
    filename = nameBuf;
  }

  // The 4KB transfer buffer below was a stack array, which made this frame 4416
  // bytes (measured with -fstack-usage on the riscv32 target) — 17x the
  // 256-byte limit in the Resource Protocol, and over half of the stack it runs
  // on: HTTP handlers are dispatched from the Arduino loopTask, whose stack is
  // 8192 bytes, with the WebServer request-parse frames already on it and the
  // HalStorage/SdFat/FATFS read frames still to come underneath.
  //
  // One transient heap block per download instead. This is not a hot path: a
  // single SD read + socket write of a 4KB chunk dwarfs the allocation, which
  // happens once per request, not per chunk. unique_ptr frees it on every
  // return path. Allocated before the response headers go out so that an OOM
  // can still be reported as a 500 (once send(200) has run, it cannot).
  const size_t chunkSize = 4096;
  auto buffer = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[chunkSize]);
  if (!buffer) {
    LOG_ERR("WEB", "OOM: %d bytes for download buffer", static_cast<int>(chunkSize));
    file.close();
    server->send(500, "text/plain", "Out of memory");
    return;
  }

  server->setContentLength(file.size());
  server->sendHeader("Content-Disposition", "attachment; filename=\"" + filename + "\"");
  server->send(200, contentType.c_str(), "");

  NetworkClient client = server->client();

  bool downloadOk = true;
  while (downloadOk && file.available()) {
    int result = file.read(buffer.get(), chunkSize);
    if (result <= 0) break;
    size_t bytesRead = static_cast<size_t>(result);
    size_t totalWritten = 0;
    while (totalWritten < bytesRead) {
      resetTaskWatchdogIfSubscribed();
      size_t wrote = client.write(buffer.get() + totalWritten, bytesRead - totalWritten);
      if (wrote == 0) {
        downloadOk = false;
        break;
      }
      totalWritten += wrote;
    }
  }
  client.clear();
  file.close();
}

// Diagnostic counters for upload performance analysis
static unsigned long uploadStartTime = 0;
static unsigned long totalWriteTime = 0;
static size_t writeCount = 0;
// Bytes of the current form upload the card has taken, for the reply when it
// stops taking them.
static size_t uploadBytesOnCard = 0;

static bool flushUploadBuffer(CrossPointWebServer::UploadState& state) {
  if (state.bufferPos > 0 && state.file) {
    resetTaskWatchdogIfSubscribed();  // Reset watchdog before potentially slow SD write
    const unsigned long writeStart = millis();
    const size_t written = state.file.write(state.buffer, state.bufferPos);
    totalWriteTime += millis() - writeStart;
    writeCount++;
    uploadBytesOnCard += written;
    resetTaskWatchdogIfSubscribed();  // Reset watchdog after SD write

    if (written != state.bufferPos) {
      LOG_DBG("WEB", "[UPLOAD] Buffer flush failed: expected %d, wrote %d", state.bufferPos, written);
      state.bufferPos = 0;
      return false;
    }
    state.bufferPos = 0;
  }
  return true;
}

// The card stopped taking a form upload partway (a full card, usually). The
// partial file is removed and the reply is the one a WebDAV PUT gives in the
// same spot. Left under its final name it was a truncated book in the library,
// and the retry after freeing space was refused as "File already exists"
// (review 2026-11-27).
static String uploadDestPath(const CrossPointWebServer::UploadState& state) {
  String filePath = state.path;
  if (!filePath.endsWith("/")) filePath += "/";
  filePath += state.fileName;
  return filePath;
}

// The path being written: the destination itself, or "<dest>.part" while
// overwriting (upstream daf0c1774), so a failed upload keeps the old file.
static String uploadWritePath(const CrossPointWebServer::UploadState& state) {
  return state.staged ? uploadDestPath(state) + ".part" : uploadDestPath(state);
}

static void discardFailedUpload(CrossPointWebServer::UploadState& state) {
  state.file.close();  // before the remove
  const String filePath = uploadWritePath(state);
  resetTaskWatchdogIfSubscribed();
  const bool removed = Storage.remove(filePath.c_str());
  resetTaskWatchdogIfSubscribed();
  char reason[160];
  snprintf(
      reason, sizeof(reason), "Write to the card failed after %lu bytes (the card may be full). %s",
      static_cast<unsigned long>(uploadBytesOnCard),
      removed ? "The upload was discarded" : "The partial file could not be removed: delete it before uploading again");
  state.error = reason;
  state.errorCode = 500;
  LOG_ERR("WEB", "[UPLOAD] %s: %s", filePath.c_str(), reason);
}

// A request can carry several file parts, and `state` describes one at a time.
// This adds the part `state` now describes to the request's tally, once it is
// finished: when the next part starts, and when the reply is written.
static void tallyFinishedPart(CrossPointWebServer::UploadState& state) {
  using UploadState = CrossPointWebServer::UploadState;
  if (state.success) {
    state.partsStored++;
    const size_t longer = state.storedNames.length() + 2 + state.fileName.length();
    if (state.storedNames.isEmpty()) {
      state.storedNames = state.fileName;
      state.storedNamesListed = 1;
    } else if (state.storedNamesListed + 1 == state.partsStored && longer <= UploadState::STORED_NAMES_MAX) {
      state.storedNames += ", ";
      state.storedNames += state.fileName;
      state.storedNamesListed++;
    }
    return;
  }
  if (state.partsRefused++ > 0) return;
  state.firstRefusal = state.fileName.isEmpty() ? String("a file with no name") : state.fileName;
  state.firstRefusal += " (";
  state.firstRefusal += state.error.isEmpty() ? String("Unknown error during upload") : state.error;
  state.firstRefusal += ")";
  state.firstRefusalCode = state.errorCode;
}

static void clearPartTally(CrossPointWebServer::UploadState& state) {
  state.partsStored = 0;
  state.partsRefused = 0;
  state.firstRefusal = "";
  state.firstRefusalCode = 400;
  state.storedNames = "";
  state.storedNamesListed = 0;
}

void CrossPointWebServer::handleUpload(UploadState& state) const {
  static size_t lastLoggedSize = 0;

  // Reset watchdog at start of every upload callback - HTTP parsing can be slow
  resetTaskWatchdogIfSubscribed();

  // Safety check: ensure server is still valid
  if (!running || !server) {
    LOG_DBG("WEB", "[UPLOAD] ERROR: handleUpload called but server not running!");
    return;
  }

  // A body with no form around it: there is no upload to read, and
  // handleUploadPost() answers "Nothing was uploaded" (requestIsMultipart).
  if (!requestIsMultipart(*server)) return;

  const HTTPUpload& upload = server->upload();

  if (upload.status == UPLOAD_FILE_START) {
    // Reset watchdog - this is the critical 1% crash point
    resetTaskWatchdogIfSubscribed();

    // The fields reset below are per part. A second file part in the same
    // request used to erase the first one's outcome with them, and the reply
    // spoke for the last part alone: a refused first file read as "200 File
    // uploaded successfully", a stored first file as a 400 (review
    // 2026-11-27). So the finished part is counted before it is forgotten.
    if (state.filePartSeen) {
      tallyFinishedPart(state);
    } else {
      clearPartTally(state);
    }

    state.fileName = upload.filename;
    state.size = 0;
    state.success = false;
    state.error = "";
    state.errorCode = 400;
    state.filePartSeen = true;
    uploadStartTime = millis();
    lastLoggedSize = 0;
    state.bufferPos = 0;
    totalWriteTime = 0;
    writeCount = 0;
    uploadBytesOnCard = 0;

    // A browser form submitted with no file chosen still sends the file part,
    // with an empty name and no bytes.
    if (state.fileName.isEmpty()) {
      state.error = "Nothing was uploaded: no file was chosen";
      LOG_DBG("WEB", "[UPLOAD] Rejected: file part with no name");
      return;
    }

    if (!FsHelpers::isSafePathComponent(state.fileName)) {
      state.error = "Invalid file name";
      LOG_DBG("WEB", "[UPLOAD] Rejected unsafe filename: %s", state.fileName.c_str());
      return;
    }

    // Get upload path from query parameter (defaults to root if not specified)
    // Note: We use query parameter instead of form data because multipart form
    // fields aren't available until after file upload completes
    if (server->hasArg("path")) {
      state.path = normalizeWebPath(server->arg("path"));
    } else {
      state.path = "/";
    }
    if (isProtectedPath(state.path)) {
      state.error = "Cannot upload into a protected folder";
      LOG_DBG("WEB", "[UPLOAD] Rejected protected path: %s", state.path.c_str());
      return;
    }

    LOG_DBG("WEB", "[UPLOAD] START: %s to path: %s", state.fileName.c_str(), state.path.c_str());
    LOG_DBG("WEB", "[UPLOAD] Free heap: %d bytes", ESP.getFreeHeap());

    String filePath = state.path;
    if (!filePath.endsWith("/")) filePath += "/";
    filePath += state.fileName;

    // The File Transfer page is writing this very name over its WebSocket.
    // Its partial file is on the card, so the check below would answer "File
    // already exists", which is not what is in the way (R-01).
    if (webUploadIsWriting(filePath.c_str())) {
      state.error = webUploadLockMessage();
      state.errorCode = 423;
      LOG_DBG("WEB", "[UPLOAD] Locked by a WebSocket upload: %s", filePath.c_str());
      return;
    }

    // Check if file already exists - SD operations can be slow
    resetTaskWatchdogIfSubscribed();
    state.staged = false;
    if (Storage.exists(filePath.c_str())) {
      const String overwrite = server->arg("overwrite");
      if (overwrite != "1" && overwrite != "true") {
        state.error = "File already exists: " + state.fileName;
        LOG_DBG("WEB", "[UPLOAD] Collision: %s", filePath.c_str());
        return;
      }
      HalFile existing = Storage.open(filePath.c_str());
      if (existing && existing.isDirectory()) {
        state.error = "A folder with this name already exists: " + state.fileName;
        LOG_DBG("WEB", "[UPLOAD] Folder collision: %s", filePath.c_str());
        return;
      }
      existing.close();
      state.staged = true;
      filePath += ".part";
    }

    // Open file for writing - this can be slow due to FAT cluster allocation
    resetTaskWatchdogIfSubscribed();
    if (!Storage.openFileForWrite("WEB", filePath, state.file)) {
      const CreateFailure failure = explainCreateFailure(state.path, state.fileName);
      state.error = failure.reason;
      state.errorCode = failure.status;
      LOG_DBG("WEB", "[UPLOAD] FAILED to create file: %s (%s)", filePath.c_str(), state.error.c_str());
      return;
    }
    resetTaskWatchdogIfSubscribed();

    LOG_DBG("WEB", "[UPLOAD] File created successfully: %s", filePath.c_str());
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (dropUploadIfCancelled()) return;
    if (state.file && state.error.isEmpty()) {
      // Buffer incoming data and flush when buffer is full
      // This reduces SD card write operations and improves throughput
      const uint8_t* data = upload.buf;
      size_t remaining = upload.currentSize;

      while (remaining > 0) {
        const size_t space = UploadState::UPLOAD_BUFFER_SIZE - state.bufferPos;
        const size_t toCopy = (remaining < space) ? remaining : space;

        memcpy(state.buffer + state.bufferPos, data, toCopy);
        state.bufferPos += toCopy;
        data += toCopy;
        remaining -= toCopy;

        // Flush buffer when full
        if (state.bufferPos >= UploadState::UPLOAD_BUFFER_SIZE) {
          if (!flushUploadBuffer(state)) {
            discardFailedUpload(state);
            return;
          }
        }
      }

      state.size += upload.currentSize;

      // Log progress every 100KB
      if (state.size - lastLoggedSize >= 102400) {
        const unsigned long elapsed = millis() - uploadStartTime;
        const float kbps = (elapsed > 0) ? (state.size / 1024.0) / (elapsed / 1000.0) : 0;
        LOG_DBG("WEB", "[UPLOAD] %d bytes (%.1f KB), %.1f KB/s, %d writes", state.size, state.size / 1024.0, kbps,
                writeCount);
        lastLoggedSize = state.size;
      }
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (!server->client().connected()) return;
    if (state.file) {
      // Flush any remaining buffered data
      if (!flushUploadBuffer(state)) {
        discardFailedUpload(state);
        return;
      }
      // close() writes the final size: a failed close is a failed write, and
      // must not replace the original (upstream daf0c1774).
      if (!state.file.close() && state.error.isEmpty()) state.error = "Failed to write final data to SD card";
      bool keepStaged = false;
      if (state.error.isEmpty() && state.staged) {
        resetTaskWatchdogIfSubscribed();  // removing a large original walks its cluster chain
        const String dest = uploadDestPath(state);
        const String part = uploadWritePath(state);
        const bool removed = Storage.remove(dest.c_str());
        resetTaskWatchdogIfSubscribed();
        if (!removed || !Storage.rename(part.c_str(), dest.c_str())) {
          LOG_ERR("WEB", "[UPLOAD] Replace failed: %s", dest.c_str());
          // If the original is gone, the staged copy is the only one left: keep it.
          keepStaged = !Storage.exists(dest.c_str());
          state.error = keepStaged ? "Replace failed; the new file is kept as " + state.fileName + ".part"
                                   : "Failed to replace the existing file";
          if (keepStaged) clearBookCache(dest.c_str());  // the original is gone
          state.errorCode = 500;
        }
      }
      if (!state.error.isEmpty() && !keepStaged) {
        resetTaskWatchdogIfSubscribed();
        Storage.remove(uploadWritePath(state).c_str());
      }

      if (state.error.isEmpty()) {
        state.success = true;
        const unsigned long elapsed = millis() - uploadStartTime;
        const float avgKbps = (elapsed > 0) ? (state.size / 1024.0) / (elapsed / 1000.0) : 0;
        const float writePercent = (elapsed > 0) ? (totalWriteTime * 100.0 / elapsed) : 0;
        LOG_DBG("WEB", "[UPLOAD] Complete: %s (%d bytes in %lu ms, avg %.1f KB/s)", state.fileName.c_str(), state.size,
                elapsed, avgKbps);
        LOG_DBG("WEB", "[UPLOAD] Diagnostics: %d writes, total write time: %lu ms (%.1f%%)", writeCount, totalWriteTime,
                writePercent);

        // Clear epub cache after uploading the file
        String filePath = state.path;
        if (!filePath.endsWith("/")) filePath += "/";
        filePath += state.fileName;
        clearBookCache(filePath.c_str());
        sleepImageChanged(filePath.c_str());
      }
    }
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    state.bufferPos = 0;  // Discard buffered data
    if (state.file) {
      state.file.close();
      // Try to delete the incomplete file (the staged copy when overwriting)
      Storage.remove(uploadWritePath(state).c_str());
    }
    state.error = "Upload aborted";
    // The parser gives up on the request here and handleUploadPost() never
    // runs for it, so nothing is left for a later request to answer from.
    state.success = false;
    state.filePartSeen = false;
    LOG_DBG("WEB", "Upload aborted");
  }
}

void CrossPointWebServer::handleUploadForm() const {
  server->send_P(200, "text/html; charset=utf-8", UPLOAD_FORM_HTML, sizeof(UPLOAD_FORM_HTML) - 1);
}

void CrossPointWebServer::handleUploadPost(UploadState& state) const {
  // charset: after the no-script form (GET /upload) this reply IS the page the
  // browser shows, and without it a name like "Ñandú.epub" read as Latin-1.
  //
  // `state` outlives the request and only a file part resets it, so a POST
  // with NO file part used to be answered from whatever the last upload left:
  // "200 File uploaded successfully: <that file>", with nothing written. That
  // is one slip away in curl (-F "file=NAME" without the @, --data-binary, the
  // folder field alone) and on this reply curl -F has no other success signal
  // (review 2026-11-27, R-02). The result is therefore claimed once, by the
  // request whose file part produced it, and cleared.
  const bool hadFilePart = state.filePartSeen;
  const bool success = hadFilePart && state.success;
  if (hadFilePart) tallyFinishedPart(state);  // the last part, or the only one
  state.filePartSeen = false;
  state.success = false;
  if (!hadFilePart) {
    server->send(400, "text/plain; charset=utf-8",
                 "Nothing was uploaded: the request had no file in it. With curl, send one as -F \"file=@NAME\" "
                 "(the @ is what reads the file), or use curl -T NAME http://ADDRESS/FOLDER/");
    return;
  }
  // Several file parts in one request: the reply speaks for all of them, and
  // it is not a 200 unless every one was stored. A request with one file part
  // (the page, the plain form, the documented curl -F) is answered below,
  // exactly as before.
  const unsigned parts = state.partsStored + state.partsRefused;
  if (parts > 1) {
    // Counts go through snprintf: the host's String has no unsigned constructor.
    char text[48];
    String names = state.storedNames;
    if (state.partsStored > state.storedNamesListed) {
      snprintf(text, sizeof(text), " and %u more", state.partsStored - state.storedNamesListed);
      names += text;
    }
    String reply;
    int status = 200;
    if (state.partsRefused == 0) {
      snprintf(text, sizeof(text), "%u files uploaded successfully: ", parts);
      reply = text;
      reply += names;
    } else {
      status = state.firstRefusalCode;
      snprintf(text, sizeof(text), "%u of %u files stored. Not stored: ", state.partsStored, parts);
      reply = text;
      reply += state.firstRefusal;
      if (state.partsRefused > 1) {
        snprintf(text, sizeof(text), " and %u more", state.partsRefused - 1);
        reply += text;
      }
      if (state.partsStored > 0) {
        reply += ". Stored: ";
        reply += names;
      }
    }
    clearPartTally(state);
    server->send(status, "text/plain; charset=utf-8", reply);
    return;
  }
  clearPartTally(state);
  if (success) {
    server->send(200, "text/plain; charset=utf-8", "File uploaded successfully: " + state.fileName);
  } else {
    const String error = state.error.isEmpty() ? "Unknown error during upload" : state.error;
    server->send(state.errorCode, "text/plain; charset=utf-8", error);
  }
}

void CrossPointWebServer::handleCreateFolder() const {
  // Get folder name from form data
  if (!server->hasArg("name")) {
    server->send(400, "text/plain", "Missing folder name");
    return;
  }

  const String folderName = server->arg("name");

  // Validate folder name
  if (folderName.isEmpty()) {
    server->send(400, "text/plain", "Folder name cannot be empty");
    return;
  }
  if (!FsHelpers::isSafePathComponent(folderName)) {
    LOG_DBG("WEB", "Rejected unsafe folder name: %s", folderName.c_str());
    server->send(400, "text/plain", "Invalid folder name");
    return;
  }
  if (isProtectedItemName(folderName)) {
    LOG_DBG("WEB", "Rejected protected folder name: %s", folderName.c_str());
    server->send(403, "text/plain", "Cannot create protected item");
    return;
  }

  // Get parent path
  String parentPath = "/";
  if (server->hasArg("path")) {
    parentPath = normalizeWebPath(server->arg("path"));
  }
  if (isProtectedPath(parentPath)) {
    server->send(403, "text/plain", "Cannot create inside a protected folder");
    return;
  }

  // Build full folder path
  String folderPath = parentPath;
  if (!folderPath.endsWith("/")) folderPath += "/";
  folderPath += folderName;

  LOG_DBG("WEB", "Creating folder: %s", folderPath.c_str());

  // Check if already exists
  if (Storage.exists(folderPath.c_str())) {
    server->send(400, "text/plain", "Folder already exists");
    return;
  }

  // Create the folder
  if (Storage.mkdir(folderPath.c_str())) {
    LOG_DBG("WEB", "Folder created successfully: %s", folderPath.c_str());
    server->send(200, "text/plain", "Folder created: " + folderName);
  } else {
    LOG_DBG("WEB", "Failed to create folder: %s", folderPath.c_str());
    server->send(500, "text/plain", "Failed to create folder");
  }
}

void CrossPointWebServer::handleRename() const {
  if (!server->hasArg("path") || !server->hasArg("name")) {
    server->send(400, "text/plain", "Missing path or new name");
    return;
  }

  String itemPath = normalizeWebPath(server->arg("path"));
  String newName = server->arg("name");
  newName.trim();

  if (itemPath.isEmpty() || itemPath == "/") {
    server->send(400, "text/plain", "Invalid path");
    return;
  }
  if (newName.isEmpty()) {
    server->send(400, "text/plain", "New name cannot be empty");
    return;
  }
  if (newName.indexOf('/') >= 0 || newName.indexOf('\\') >= 0) {
    server->send(400, "text/plain", "Invalid file name");
    return;
  }
  if (isProtectedItemName(newName)) {
    server->send(403, "text/plain", "Cannot rename to protected name");
    return;
  }

  const String itemName = itemPath.substring(itemPath.lastIndexOf('/') + 1);
  if (isProtectedPath(itemPath)) {
    server->send(403, "text/plain", "Cannot rename protected item");
    return;
  }
  if (newName == itemName) {
    server->send(200, "text/plain", "Name unchanged");
    return;
  }

  if (!Storage.exists(itemPath.c_str())) {
    server->send(404, "text/plain", "Item not found");
    return;
  }
  if (webUploadIsWriting(itemPath.c_str())) {
    server->send(409, "text/plain", "File is still uploading");
    return;
  }

  HalFile file = Storage.open(itemPath.c_str());
  if (!file) {
    server->send(500, "text/plain", "Failed to open file");
    return;
  }
  if (file.isDirectory()) {
    file.close();
    server->send(400, "text/plain", "Only files can be renamed");
    return;
  }

  String parentPath = itemPath.substring(0, itemPath.lastIndexOf('/'));
  if (parentPath.isEmpty()) {
    parentPath = "/";
  }
  String newPath = parentPath;
  if (!newPath.endsWith("/")) {
    newPath += "/";
  }
  newPath += newName;

  if (Storage.exists(newPath.c_str())) {
    file.close();
    server->send(409, "text/plain", "Target already exists");
    return;
  }

  clearBookCache(itemPath.c_str());
  const bool success = file.rename(newPath.c_str());
  file.close();

  if (success) {
    sleepImageChanged(newPath.c_str());
    LOG_DBG("WEB", "Renamed file: %s -> %s", itemPath.c_str(), newPath.c_str());
    server->send(200, "text/plain", "Renamed successfully");
  } else {
    LOG_ERR("WEB", "Failed to rename file: %s -> %s", itemPath.c_str(), newPath.c_str());
    server->send(500, "text/plain", "Failed to rename file");
  }
}

void CrossPointWebServer::handleMove() const {
  if (!server->hasArg("path") || !server->hasArg("dest")) {
    server->send(400, "text/plain", "Missing path or destination");
    return;
  }

  String itemPath = normalizeWebPath(server->arg("path"));
  String destPath = normalizeWebPath(server->arg("dest"));

  if (itemPath.isEmpty() || itemPath == "/") {
    server->send(400, "text/plain", "Invalid path");
    return;
  }
  if (destPath.isEmpty()) {
    server->send(400, "text/plain", "Invalid destination");
    return;
  }

  const String itemName = itemPath.substring(itemPath.lastIndexOf('/') + 1);
  if (isProtectedPath(itemPath)) {
    server->send(403, "text/plain", "Cannot move protected item");
    return;
  }
  if (destPath != "/") {
    if (isProtectedPath(destPath)) {
      server->send(403, "text/plain", "Cannot move into protected folder");
      return;
    }
  }

  if (!Storage.exists(itemPath.c_str())) {
    server->send(404, "text/plain", "Item not found");
    return;
  }

  HalFile file = Storage.open(itemPath.c_str());
  if (!file) {
    server->send(500, "text/plain", "Failed to open file");
    return;
  }
  if (file.isDirectory()) {
    file.close();
    server->send(400, "text/plain", "Only files can be moved");
    return;
  }

  if (!Storage.exists(destPath.c_str())) {
    file.close();
    server->send(404, "text/plain", "Destination not found");
    return;
  }
  HalFile destDir = Storage.open(destPath.c_str());
  if (!destDir || !destDir.isDirectory()) {
    if (destDir) {
      destDir.close();
    }
    file.close();
    server->send(400, "text/plain", "Destination is not a folder");
    return;
  }
  destDir.close();

  String newPath = destPath;
  if (!newPath.endsWith("/")) {
    newPath += "/";
  }
  newPath += itemName;

  if (newPath == itemPath) {
    file.close();
    server->send(200, "text/plain", "Already in destination");
    return;
  }
  if (Storage.exists(newPath.c_str())) {
    file.close();
    server->send(409, "text/plain", "Target already exists");
    return;
  }
  if (webUploadIsWriting(itemPath.c_str())) {
    file.close();
    server->send(409, "text/plain", "File is still uploading");
    return;
  }

  clearBookCache(itemPath.c_str());
  const bool success = file.rename(newPath.c_str());
  file.close();

  if (success) {
    sleepImageChanged(newPath.c_str());
    LOG_DBG("WEB", "Moved file: %s -> %s", itemPath.c_str(), newPath.c_str());
    server->send(200, "text/plain", "Moved successfully");
  } else {
    LOG_ERR("WEB", "Failed to move file: %s -> %s", itemPath.c_str(), newPath.c_str());
    server->send(500, "text/plain", "Failed to move file");
  }
}

void CrossPointWebServer::handleDelete() const {
  // To ensure backwards compatibility, plain `path` is mapped
  // to a single element JSON array.
  bool hasPathArg = server->hasArg("path");
  bool hasPathsArg = server->hasArg("paths");
  // Check 'paths' or `path` argument is provided
  if (!(hasPathArg || hasPathsArg)) {
    server->send(400, "text/plain", "Missing `path` or `paths` argument");
    return;
  }
  if (hasPathArg && hasPathsArg) {
    server->send(400, "text/plain", "Provide either 'path' or 'paths', not both");
    return;
  }

  // Parse paths
  String pathsArg;
  JsonDocument doc;
  DeserializationError error = DeserializationError(DeserializationError::Code::Ok);
  if (hasPathsArg) {
    pathsArg = server->arg("paths");
    error = deserializeJson(doc, pathsArg);
  } else {
    pathsArg = server->arg("path");
    doc.add(pathsArg);
  }
  if (error) {
    server->send(400, "text/plain", "Invalid paths format");
    return;
  }

  auto paths = doc.as<JsonArray>();
  if (paths.isNull() || paths.size() == 0) {
    server->send(400, "text/plain", "No paths provided");
    return;
  }

  // Iterate over paths and delete each item
  bool allSuccess = true;
  String failedItems;

  for (const auto& p : paths) {
    auto itemPath = normalizeWebPath(p.as<String>());

    // Validate path
    if (itemPath.isEmpty() || itemPath == "/") {
      failedItems += itemPath + " (cannot delete root); ";
      allSuccess = false;
      continue;
    }

    // Normalized like every other mutating handler (rename, move, WebDAV):
    // webUploadIsWriting() below compares text, and SdFat collapses "//" and
    // resolves "." -- so "/books//a.epub" used to pass the guard and delete a
    // file a WebSocket upload was still writing into, the B-073 cross-link the
    // guard exists to prevent (P0/P1 sweep 2026-11-07).
    itemPath = normalizeWebPath(itemPath);
    if (itemPath == "/") {
      failedItems += itemPath + " (cannot delete root); ";
      allSuccess = false;
      continue;
    }

    // Security check: prevent deletion of protected items
    const String itemName = itemPath.substring(itemPath.lastIndexOf('/') + 1);

    // Hidden/system files are protected, in any component of the path.
    if (isProtectedPath(itemPath)) {
      failedItems += itemPath + " (hidden/system file); ";
      allSuccess = false;
      continue;
    }

    // Check against explicitly protected items
    bool isProtected = false;
    for (const auto* item : HIDDEN_ITEMS) {
      if (itemName.equals(item)) {
        isProtected = true;
        break;
      }
    }
    if (isProtected) {
      failedItems += itemPath + " (protected file); ";
      allSuccess = false;
      continue;
    }

    // Check if item exists
    if (!Storage.exists(itemPath.c_str())) {
      failedItems += itemPath + " (not found); ";
      allSuccess = false;
      continue;
    }
    if (webUploadIsWriting(itemPath.c_str())) {
      failedItems += itemPath + " (still uploading); ";
      allSuccess = false;
      continue;
    }

    // Decide whether it's a directory or file by opening it
    bool success = false;
    HalFile f = Storage.open(itemPath.c_str());
    if (f && f.isDirectory()) {
      // For folders, ensure empty before removing
      HalFile entry = f.openNextFile();
      if (entry) {
        entry.close();
        f.close();
        failedItems += itemPath + " (folder not empty); ";
        allSuccess = false;
        continue;
      }
      f.close();
      success = Storage.rmdir(itemPath.c_str());
    } else {
      // It's a file (or couldn't open as dir) — remove file
      if (f) f.close();
      success = Storage.remove(itemPath.c_str());
      clearBookCache(itemPath.c_str());
      if (success) sleepImageChanged(itemPath.c_str());
    }

    if (!success) {
      failedItems += itemPath + " (deletion failed); ";
      allSuccess = false;
    }
  }

  if (allSuccess) {
    server->send(200, "text/plain", "All items deleted successfully");
  } else {
    server->send(500, "text/plain", "Failed to delete some items: " + failedItems);
  }
}

void CrossPointWebServer::handleSettingsPage() const {
  sendStaticContent(server.get(), SettingsPageHtml, sizeof(SettingsPageHtml), SettingsPageHtmlETag, "text/html");
  LOG_DBG("WEB", "Served settings page");
}

void CrossPointWebServer::handleGetSettings() const {
  // Pass the SD font registry so the fontFamily setting's enumStringValues
  // includes SD-resident families — otherwise the web API only exposes the
  // three built-in fonts.
  const auto& settings = getSettingsList(&sdFontSystem.registry());

  server->setContentLength(CONTENT_LENGTH_UNKNOWN);
  server->send(200, "application/json", "");
  server->sendContent("[");

  char output[512];
  constexpr size_t outputSize = sizeof(output);
  bool seenFirst = false;
  JsonDocument doc;

  for (const auto& s : settings) {
    if (!s.key) continue;  // Skip ACTION-only entries

    doc.clear();
    doc["key"] = s.key;
    doc["name"] = I18N.get(s.nameId);
    doc["category"] = I18N.get(s.category);

    switch (s.type) {
      case SettingType::TOGGLE: {
        doc["type"] = "toggle";
        if (s.valuePtr) {
          doc["value"] = static_cast<int>(SETTINGS.*(s.valuePtr));
        }
        break;
      }
      case SettingType::ENUM: {
        doc["type"] = "enum";
        if (s.valuePtr) {
          doc["value"] = static_cast<int>(SETTINGS.*(s.valuePtr));
        } else if (s.valueGetter) {
          doc["value"] = static_cast<int>(s.valueGetter());
        }
        JsonArray options = doc["options"].to<JsonArray>();
        if (!s.enumStringValues.empty()) {
          for (const auto& opt : s.enumStringValues) {
            options.add(opt);
          }
        } else {
          for (const auto& opt : s.enumValues) {
            options.add(I18N.get(opt));
          }
        }
        break;
      }
      case SettingType::VALUE: {
        doc["type"] = "value";
        if (s.valuePtr) {
          doc["value"] = s.shown(SETTINGS.*(s.valuePtr));
        }
        // Shown units, the numbers the row on the reader says (SettingInfo::shown).
        doc["min"] = s.shown(s.valueRange.min);
        doc["max"] = s.shown(s.valueRange.max);
        doc["step"] = s.valueRange.step * s.shownScale;
        break;
      }
      case SettingType::STRING: {
        doc["type"] = "string";
        if (s.stringGetter) {
          doc["value"] = s.stringGetter();
        } else if (s.stringMaxLen > 0) {
          doc["value"] = reinterpret_cast<const char*>(&SETTINGS) + s.stringOffset;
        }
        break;
      }
      default:
        continue;
    }

    const char* json = output;
    // Only entries over the stack buffer use the heap, e.g. a picker with many SD families (upstream 91e9efc37).
    std::unique_ptr<char[]> large;
    size_t len = serializeJson(doc, output, outputSize);
    if (len >= outputSize) {
      len = measureJson(doc);
      large.reset(new (std::nothrow) char[len + 1]);
      if (!large) {
        LOG_ERR("WEB", "OOM: setting JSON for %s (%zu bytes)", s.key, len);
        continue;
      }
      serializeJson(doc, large.get(), len + 1);
      json = large.get();
    }

    if (seenFirst) {
      server->sendContent(",");
    } else {
      seenFirst = true;
    }
    server->sendContent(json, len);
    yield();                          // Yield to allow WiFi and other tasks to process during a slow send
    resetTaskWatchdogIfSubscribed();  // Reset watchdog: each sendContent() is a blocking network write
  }

  server->sendContent("]");
  server->sendContent("");
  LOG_DBG("WEB", "Served settings API");
}

void CrossPointWebServer::handlePostSettings() {
  if (!server->hasArg("plain")) {
    server->send(400, "text/plain", "Missing JSON body");
    return;
  }

  const String body = server->arg("plain");
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, body);
  if (err) {
    server->send(400, "text/plain", String("Invalid JSON: ") + err.c_str());
    return;
  }

  const auto& settings = getSettingsList(&sdFontSystem.registry());

  // Checked before any setting changes (upstream d4bc48688): the copy into a fixed buffer would silently
  // cut a long value, or one with an embedded NUL.
  for (const auto& s : settings) {
    if (!s.key || s.type != SettingType::STRING || s.stringSetter || s.stringMaxLen == 0) continue;
    if (!doc[s.key].is<const char*>()) continue;
    const std::string val = doc[s.key].as<std::string>();
    if (val.size() >= s.stringMaxLen || val.find('\0') != std::string::npos) {
      server->send(400, "text/plain",
                   String(I18N.get(s.nameId)) + ": at most " + String(s.stringMaxLen - 1) + " bytes, no NUL");
      return;
    }
  }

  int applied = 0;
  for (const auto& s : settings) {
    if (!s.key) continue;
    if (!doc[s.key].is<JsonVariant>()) continue;

    switch (s.type) {
      case SettingType::TOGGLE: {
        const int val = doc[s.key].as<int>() ? 1 : 0;
        if (s.valuePtr) {
          SETTINGS.*(s.valuePtr) = val;
        }
        applied++;
        break;
      }
      case SettingType::ENUM: {
        const int val = doc[s.key].as<int>();
        const int maxVal = s.enumStringValues.empty() ? static_cast<int>(s.enumValues.size())
                                                      : static_cast<int>(s.enumStringValues.size());
        if (val >= 0 && val < maxVal) {
          if (s.valuePtr) {
            SETTINGS.*(s.valuePtr) = static_cast<uint8_t>(val);
          } else if (s.valueSetter) {
            s.valueSetter(static_cast<uint8_t>(val));
          }
          applied++;
        }
        break;
      }
      case SettingType::VALUE: {
        // The page sends shown units; an off-grid value (62 on a by-5 row)
        // takes the nearest step the row can show rather than being dropped.
        const int shownVal = doc[s.key].as<int>();
        const int off = shownVal - s.shownOffset;
        const int val = (off >= 0 ? off + s.shownScale / 2 : off - s.shownScale / 2) / s.shownScale;
        if (val >= s.valueRange.min && val <= s.valueRange.max) {
          if (s.valuePtr) {
            SETTINGS.*(s.valuePtr) = static_cast<uint8_t>(val);
          }
          applied++;
        }
        break;
      }
      case SettingType::STRING: {
        const std::string val = doc[s.key].as<std::string>();
        if (s.stringSetter) {
          s.stringSetter(val);
        } else if (s.stringMaxLen > 0) {
          char* ptr = reinterpret_cast<char*>(&SETTINGS) + s.stringOffset;
          strncpy(ptr, val.c_str(), s.stringMaxLen - 1);
          ptr[s.stringMaxLen - 1] = '\0';
        }
        applied++;
        break;
      }
      default:
        break;
    }
  }

  // The ligature preference needs two things the generic loop above cannot do,
  // because that loop writes the byte and the char[] and stops.
  //
  // First, CANONICALIZE. The stored spec has to be the canonical spelling --
  // sorted, deduped, malformed tokens dropped -- and until 2026-08-25 only
  // fromJson() did that. So a POST of `"st, fh"` was stored verbatim and the
  // settings GET echoed it back verbatim, while the next boot canonicalized it
  // to `"st"`: the space makes ` fh` three codepoints, which is a malformed
  // token and is dropped. The API accepted a value, showed it back, and threw
  // half of it away out of sight. Normalizing HERE means what is stored is what
  // is echoed, and the drop -- if there is one -- happens where the client can
  // see it rather than at the next power-on.
  //
  // Second, RE-PUSH. lib/EpdFont holds its own parsed copy and cannot read this
  // struct, so without this a POST persists correctly and then changes nothing
  // until the next boot. Unconditional: it parses at most a couple of dozen
  // pairs, and it cannot be wrong for a POST that touched neither row.
  const bool ligatureSpecRewritten = SETTINGS.normalizeLigatureSpec();
  SETTINGS.applyLigaturePreference();
  SETTINGS.saveToFile();

  LOG_DBG("WEB", "Applied %d setting(s)", applied);
  String reply = String("Applied ") + String(applied) + " setting(s)";
  if (ligatureSpecRewritten) {
    // SURFACED, not silent. The client asked for something this device cannot
    // hold, and the honest answer is the value it actually has -- a toggle row
    // that quietly loses a pair reads as a setting that does not stick.
    LOG_DBG("WEB", "Ligature spec canonicalized to '%s'", SETTINGS.ligaturesOff);
    reply += String("; ligaturesOff stored as \"") + String(SETTINGS.ligaturesOff) + String("\"");
  }
  server->send(200, "text/plain", reply);
}

// Uses POST (not HTTP DELETE) because ESP32 WebServer doesn't support DELETE with body.
// ---- Wi-Fi Credentials API ----

void CrossPointWebServer::handleGetWifiNetworks() const {
  const auto credentials = WIFI_STORE.getCredentialSummaries();

  // Stream JSON array incrementally to avoid allocating the full response in memory
  server->setContentLength(CONTENT_LENGTH_UNKNOWN);
  server->send(200, "application/json", "");
  server->sendContent("[");

  char output[320];
  constexpr size_t outputSize = sizeof(output);
  JsonDocument doc;

  for (size_t i = 0; i < credentials.size(); i++) {
    doc.clear();
    doc["index"] = i;
    doc["ssid"] = credentials[i].ssid;
    // Never expose Wi-Fi passwords over the API — only indicate whether one is set
    doc["hasPassword"] = credentials[i].hasPassword;
    doc["isLastConnected"] = credentials[i].isLastConnected;

    const size_t written = serializeJson(doc, output, outputSize);
    if (written >= outputSize) continue;

    if (i > 0) server->sendContent(",");
    server->sendContent(output);
    yield();                          // Yield to allow WiFi and other tasks to process during a slow send
    resetTaskWatchdogIfSubscribed();  // Reset watchdog: each sendContent() is a blocking network write
  }

  server->sendContent("]");
  server->sendContent("");
  LOG_DBG("WEB", "Served Wi-Fi credentials API (%zu network(s))", credentials.size());
}

// The keys the firmware sends to services, write-only. Never their values:
// whether each is set and, when it is long enough, its last 4 characters --
// exactly what Settings shows (owner 2026-11-26).
void CrossPointWebServer::handleGetKeys() const {
  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  for (const keystore::Key key : keystore::kAllKeys) {
    JsonObject o = arr.add<JsonObject>();
    o["name"] = keystore::storageName(key);
    std::string value;
    const bool set = keystore::get(key, value);
    o["set"] = set;
    char tail[5];
    keystore::last4(value, tail);
    o["last4"] = tail;
  }
  String out;
  serializeJson(doc, out);
  server->send(200, "application/json", out);
}

// {"name": "githubToken"|"claudeApiKey", "value": "..."} sets a key;
// {"name": ..., "clear": true} clears it. The response never carries the
// value, and no error echoes the body.
void CrossPointWebServer::handlePostKeys() {
  // JSON only: a "simple" cross-site POST (text/plain, no preflight) is
  // refused here, and the preflight a JSON one needs is refused in
  // handleNotFound.
  if (!server->header("Content-Type").startsWith("application/json")) {
    server->send(415, "text/plain", "JSON only");
    return;
  }
  if (!server->hasArg("plain")) {
    server->send(400, "text/plain", "Missing JSON body");
    return;
  }
  JsonDocument doc;
  if (deserializeJson(doc, server->arg("plain"))) {
    server->send(400, "text/plain", "Invalid JSON");
    return;
  }
  keystore::Key key;
  if (!keystore::keyFromName(doc["name"] | "", key)) {
    server->send(400, "text/plain", "Unknown key name");
    return;
  }
  if (doc["clear"] | false) {
    keystore::clear(key);
  } else {
    const std::string value = doc["value"] | std::string("");
    if (!keystore::set(key, value)) {
      server->send(400, "text/plain",
                   "Not saved: a key cannot be empty, contain spaces or control characters, or be over 255 "
                   "characters.");
      return;
    }
  }
  JsonDocument reply;
  reply["name"] = keystore::storageName(key);
  std::string stored;
  reply["set"] = keystore::get(key, stored);
  char tail[5];
  keystore::last4(stored, tail);
  reply["last4"] = tail;
  String out;
  serializeJson(reply, out);
  server->send(200, "application/json", out);
}

void CrossPointWebServer::handlePostWifiNetwork() {
  if (!server->hasArg("plain")) {
    server->send(400, "text/plain", "Missing JSON body");
    return;
  }

  const String body = server->arg("plain");
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, body);
  if (err) {
    server->send(400, "text/plain", String("Invalid JSON: ") + err.c_str());
    return;
  }

  std::string ssid = doc["ssid"] | std::string("");
  if (ssid.empty()) {
    server->send(400, "text/plain", "SSID is required");
    return;
  }

  // The password field is optional in the JSON payload. When absent (vs. present but empty),
  // preserve the existing password for updates. Empty passwords are valid for open networks.
  bool hasPasswordField = doc["password"].is<const char*>() || doc["password"].is<std::string>();
  std::string password = doc["password"] | std::string("");

  if (doc["index"].is<int>()) {
    int idx = doc["index"].as<int>();
    if (idx < 0) {
      server->send(400, "text/plain", "Invalid network index");
      return;
    }
    const auto credential = WIFI_STORE.getCredentialAt(static_cast<size_t>(idx));
    if (!credential) {
      server->send(400, "text/plain", "Invalid network index");
      return;
    }

    const std::string oldSsid = credential->ssid;
    if (!hasPasswordField) {
      password = credential->password;
    }

    bool ok = true;
    if (oldSsid != ssid) {
      ok = WIFI_STORE.removeCredential(oldSsid) && WIFI_STORE.addCredential(ssid, password);
    } else {
      ok = WIFI_STORE.addCredential(ssid, password);
    }

    if (!ok) {
      server->send(400, "text/plain", "Failed to update Wi-Fi network");
      return;
    }

    LOG_DBG("WEB", "Updated Wi-Fi network at index %d (SSID: %s)", idx, ssid.c_str());
  } else {
    if (!WIFI_STORE.addCredential(ssid, password)) {
      server->send(400, "text/plain", "Cannot add network (limit reached)");
      return;
    }
    LOG_DBG("WEB", "Added Wi-Fi network: %s", ssid.c_str());
  }

  server->send(200, "text/plain", "OK");
}

// Uses POST (not HTTP DELETE) because ESP32 WebServer doesn't support DELETE with body.
void CrossPointWebServer::handleDeleteWifiNetwork() {
  if (!server->hasArg("plain")) {
    server->send(400, "text/plain", "Missing JSON body");
    return;
  }

  const String body = server->arg("plain");
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, body);
  if (err) {
    server->send(400, "text/plain", String("Invalid JSON: ") + err.c_str());
    return;
  }

  if (!doc["index"].is<int>()) {
    server->send(400, "text/plain", "Missing index");
    return;
  }

  int idx = doc["index"].as<int>();
  if (idx < 0) {
    server->send(400, "text/plain", "Invalid network index");
    return;
  }
  const auto ssid = WIFI_STORE.getSsidAt(static_cast<size_t>(idx));
  if (!ssid) {
    server->send(400, "text/plain", "Invalid network index");
    return;
  }

  if (!WIFI_STORE.removeCredential(*ssid)) {
    server->send(400, "text/plain", "Failed to delete Wi-Fi network");
    return;
  }

  LOG_DBG("WEB", "Deleted Wi-Fi network at index %d (SSID: %s)", idx, ssid->c_str());
  server->send(200, "text/plain", "OK");
}

// WebSocket callback trampoline
void CrossPointWebServer::wsEventCallback(uint8_t num, WStype_t type, uint8_t* payload, size_t length) {
  if (wsInstance) {
    wsInstance->onWebSocketEvent(num, type, payload, length);
  }
}

// WebSocket event handler for fast binary uploads
// Protocol:
//   1. Client sends TEXT message: "START:<filename>:<size>:<path>"
//   2. Client sends BINARY messages with file data chunks
//   3. Server sends TEXT "PROGRESS:<received>:<total>" after each chunk
//   4. Server sends TEXT "DONE" or "ERROR:<message>" when complete
void CrossPointWebServer::onWebSocketEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t length) {
  if (num < WEBSOCKETS_SERVER_CLIENT_MAX) wsLastActivity[num] = type == WStype_DISCONNECTED ? 0 : millis();
  switch (type) {
    case WStype_DISCONNECTED:
      LOG_DBG("WS", "Client %u disconnected", num);
      // Only clean up if this is the client that owns the active upload.
      // A new client may have already started a fresh upload before this
      // DISCONNECTED event fires (race condition on quick cancel + retry).
      if (num == wsUploadClientNum && wsUploadInProgress && wsUploadFile) {
        abortWsUpload("WS");
      }
      break;

    case WStype_CONNECTED: {
      LOG_DBG("WS", "Client %u connected", num);
      break;
    }

    case WStype_TEXT: {
      // Parse control messages
      String msg = String((char*)payload);
      LOG_DBG("WS", "Text from client %u: %s", num, msg.c_str());

      if (msg.startsWith("START:")) {
        // Reject any START while an upload is already active to prevent
        // leaking the open wsUploadFile handle (owning client re-START included)
        if (wsUploadInProgress) {
          wsServer->sendTXT(num, "ERROR:Upload already in progress");
          break;
        }

        // Parse: START:<filename>:<size>:<path>
        int firstColon = msg.indexOf(':', 6);
        int secondColon = msg.indexOf(':', firstColon + 1);

        if (firstColon > 0 && secondColon > 0) {
          wsUploadFileName = msg.substring(6, firstColon);
          String sizeToken = msg.substring(firstColon + 1, secondColon);
          bool sizeValid = sizeToken.length() > 0;
          int digitStart = (sizeValid && sizeToken[0] == '+') ? 1 : 0;
          if (digitStart > 0 && sizeToken.length() < 2) sizeValid = false;
          for (int i = digitStart; i < (int)sizeToken.length() && sizeValid; i++) {
            if (!isdigit((unsigned char)sizeToken[i])) sizeValid = false;
          }
          if (!sizeValid) {
            LOG_DBG("WS", "START rejected: invalid size token '%s'", sizeToken.c_str());
            wsServer->sendTXT(num, "ERROR:Invalid START format");
            return;
          }
          // toInt() saturates at LONG_MAX, so a START naming an absurd size
          // (99999999999999999999999) opened an upload that could never
          // complete and blocked every other START until the peer disconnected
          // (B-044). A single WS upload is one book or font; cap it well above
          // any real file so a bogus size is refused rather than parked.
          // The token is already all-digits (checked above), so 0 is the
          // legitimate zero-byte upload and negatives cannot occur; only the
          // upper bound matters -- toInt() saturates at LONG_MAX.
          constexpr long kMaxWsUploadBytes = 512L * 1024 * 1024;
          const long parsedSize = sizeToken.toInt();
          if (parsedSize > kMaxWsUploadBytes) {
            LOG_DBG("WS", "START rejected: size %ld exceeds %ld", parsedSize, kMaxWsUploadBytes);
            wsServer->sendTXT(num, "ERROR:Invalid START format");
            return;
          }
          // The file name is joined onto the folder below and becomes the
          // guard's target: a name carrying a separator, or "." / "..", would
          // write outside the folder and give the guard a path no other
          // handler spells the same way. Refused as handleRename refuses it.
          if (!FsHelpers::isSafePathComponent(wsUploadFileName)) {
            LOG_DBG("WS", "START rejected: invalid file name");
            wsServer->sendTXT(num, "ERROR:Invalid file name");
            return;
          }
          wsUploadSize = static_cast<size_t>(parsedSize);
          wsUploadPath = msg.substring(secondColon + 1);
          wsUploadReceived = 0;
          wsLastProgressSent = 0;
          wsUploadStartTime = millis();

          // Normalized the way every HTTP/WebDAV handler normalizes its path, so
          // webUploadIsWriting() compares like with like: a raw "//" or "/./"
          // here would slip past the guard that keeps other requests off this
          // open handle.
          wsUploadPath = normalizeWebPath(wsUploadPath);
          if (isProtectedPath(wsUploadPath)) {
            LOG_DBG("WS", "START rejected: protected path");
            wsServer->sendTXT(num, "ERROR:Cannot upload into a protected folder");
            return;
          }

          String filePath = wsUploadPath;
          if (!filePath.endsWith("/")) filePath += "/";
          filePath += wsUploadFileName;

          resetTaskWatchdogIfSubscribed();
          if (Storage.exists(filePath.c_str())) {
            LOG_DBG("WS", "Upload collision: %s", filePath.c_str());
            wsServer->sendTXT(num, "ERROR:File already exists: " + wsUploadFileName);
            return;
          }

          LOG_DBG("WS", "Starting upload: %s (%d bytes) to %s", wsUploadFileName.c_str(), wsUploadSize,
                  filePath.c_str());

          // Open file for writing
          resetTaskWatchdogIfSubscribed();
          if (!Storage.openFileForWrite("WS", filePath, wsUploadFile)) {
            wsServer->sendTXT(num, "ERROR:" + explainCreateFailure(wsUploadPath, wsUploadFileName).reason);
            wsUploadInProgress = false;
            wsUploadClientNum = 255;
            return;
          }
          resetTaskWatchdogIfSubscribed();

          // Zero-byte upload: complete immediately without waiting for BIN frames
          if (wsUploadSize == 0) {
            // Explicit close() required: file-scope global persists beyond function scope
            wsUploadFile.close();
            wsLastCompleteName = wsUploadFileName;
            wsLastCompleteSize = 0;
            wsLastCompleteAt = millis();
            LOG_DBG("WS", "Zero-byte upload complete: %s", filePath.c_str());
            clearBookCache(filePath.c_str());
            sleepImageChanged(filePath.c_str());
            wsServer->sendTXT(num, "DONE");
            wsLastProgressSent = 0;
            break;
          }

          wsUploadClientNum = num;
          wsUploadInProgress = true;
          wsUploadLastDataAt = millis();
          wsServer->sendTXT(num, "READY");
        } else {
          wsServer->sendTXT(num, "ERROR:Invalid START format");
        }
      }
      break;
    }

    case WStype_BIN: {
      if (!wsUploadInProgress || !wsUploadFile || num != wsUploadClientNum) {
        wsServer->sendTXT(num, "ERROR:No upload in progress");
        return;
      }

      // Write binary data directly to file
      size_t remaining = wsUploadSize - wsUploadReceived;
      if (length > remaining) {
        abortWsUpload("WS");
        wsServer->sendTXT(num, "ERROR:Upload overflow");
        return;
      }
      resetTaskWatchdogIfSubscribed();
      size_t written = wsUploadFile.write(payload, length);
      resetTaskWatchdogIfSubscribed();

      if (written != length) {
        abortWsUpload("WS");
        wsServer->sendTXT(num, "ERROR:Write failed - disk full?");
        return;
      }

      wsUploadReceived += written;
      // Stamped after the write, so the card's own slowness is never counted
      // as the sender going quiet.
      wsUploadLastDataAt = millis();

      // Send progress update (every 64KB or at end)
      if (wsUploadReceived - wsLastProgressSent >= 65536 || wsUploadReceived >= wsUploadSize) {
        String progress = "PROGRESS:" + String(wsUploadReceived) + ":" + String(wsUploadSize);
        wsServer->sendTXT(num, progress);
        wsLastProgressSent = wsUploadReceived;
      }

      // Check if upload complete
      if (wsUploadReceived >= wsUploadSize) {
        // Explicit close() required: file-scope global persists beyond function scope
        wsUploadFile.close();
        wsUploadInProgress = false;
        wsUploadClientNum = 255;

        wsLastCompleteName = wsUploadFileName;
        wsLastCompleteSize = wsUploadSize;
        wsLastCompleteAt = millis();

        unsigned long elapsed = millis() - wsUploadStartTime;
        float kbps = (elapsed > 0) ? (wsUploadSize / 1024.0) / (elapsed / 1000.0) : 0;

        LOG_DBG("WS", "Upload complete: %s (%d bytes in %lu ms, %.1f KB/s)", wsUploadFileName.c_str(), wsUploadSize,
                elapsed, kbps);

        // Clear epub cache after uploading the file
        String filePath = wsUploadPath;
        if (!filePath.endsWith("/")) filePath += "/";
        filePath += wsUploadFileName;
        clearBookCache(filePath.c_str());
        sleepImageChanged(filePath.c_str());

        wsServer->sendTXT(num, "DONE");
        wsLastProgressSent = 0;
      }
      break;
    }

    default:
      break;
  }
}

// --- Font management handlers ---

void CrossPointWebServer::handleFontsPage() const {
  sendStaticContent(server.get(), FontsPageHtml, sizeof(FontsPageHtml), FontsPageHtmlETag, "text/html");
  LOG_DBG("WEB", "Served fonts page");
}

void CrossPointWebServer::handleFontList() const {
  // Pick up any uploads/deletes that happened since the last reader load.
  const_cast<SdCardFontSystem&>(sdFontSystem).refreshIfDirty();
  const auto& families = sdFontSystem.registry().getFamilies();

  // Stream one family per chunk (upstream 91e9efc37): with many families, the
  // whole document plus its serialized copy does not fit in the C3's heap.
  server->setContentLength(CONTENT_LENGTH_UNKNOWN);
  server->send(200, "application/json", "");
  char head[48];
  snprintf(head, sizeof(head), "{\"maxFamilies\":%d,\"families\":[", SdCardFontRegistry::MAX_SD_FAMILIES);
  server->sendContent(head);

  JsonDocument doc;
  // Reused for every family; reallocated only for a larger entry (a few hundred bytes).
  std::unique_ptr<char[]> buf;
  size_t bufSize = 0;
  for (const auto& family : families) {
    doc.clear();
    doc["name"] = family.name;

    JsonArray sizes = doc["sizes"].to<JsonArray>();
    for (uint8_t s : family.availableSizes()) {
      sizes.add(s);
    }

    JsonArray files = doc["files"].to<JsonArray>();
    for (const auto& file : family.files) {
      JsonObject fileObj = files.add<JsonObject>();
      // Extract filename from full path
      const char* name = strrchr(file.path.c_str(), '/');
      fileObj["name"] = name ? name + 1 : file.path.c_str();

      // Stat the file for size
      HalFile f;
      if (Storage.openFileForRead("WEB", file.path.c_str(), f)) {
        fileObj["size"] = static_cast<unsigned long>(f.size());
        f.close();
      } else {
        fileObj["size"] = 0;
      }
    }

    const size_t len = 1 + measureJson(doc);  // leading comma + entry
    if (!doc.overflowed() && len + 1 > bufSize) {
      buf.reset();  // free first so two buffers are never held at once
      buf.reset(new (std::nothrow) char[len + 1]);
      bufSize = buf ? len + 1 : 0;
    }
    if (doc.overflowed() || !buf) {
      // Leave the JSON unterminated so the page reports a failed load, not a short list.
      LOG_ERR("WEB", "OOM: font list entry");
      server->sendContent("");
      return;
    }
    buf[0] = ',';
    serializeJson(doc, buf.get() + 1, bufSize - 1);
    const size_t skip = &family == &families.front() ? 1 : 0;  // no comma before the first entry
    server->sendContent(buf.get() + skip, len - skip);
    yield();
    resetTaskWatchdogIfSubscribed();  // each sendContent() is a blocking network write
  }

  server->sendContent("]}");
  server->sendContent("");
}

void CrossPointWebServer::handleFontUploadData() {
  // A body with no form around it has no upload to read (requestIsMultipart).
  if (!requestIsMultipart(*server)) return;

  HTTPUpload& upload = server->upload();

  switch (upload.status) {
    case UPLOAD_FILE_START: {
      resetTaskWatchdogIfSubscribed();
      String family = server->arg("family");
      fontUpload.file = HalFile();
      fontUpload.familyName.clear();
      fontUpload.filePath.clear();
      fontUpload.valid = false;
      fontUpload.magicChecked = false;
      fontUpload.bytesWritten = 0;
      fontUpload.bufferPos = 0;

      if (!FontInstaller::isValidFamilyName(family.c_str())) {
        LOG_ERR("WEB", "Invalid font family name: %s", family.c_str());
        break;
      }

      String filename = upload.filename;
      filename.replace(' ', '_');
      // Validate filename: rejects path traversal (../, /, \) and enforces
      // a .cpfont basename of alphanumeric + hyphen + underscore. Without
      // this an attacker could supply "../../.crosspoint/settings.json" as
      // a "filename" and have it written outside the fonts directory.
      if (!FontInstaller::isValidCpfontFilename(filename.c_str())) {
        LOG_ERR("WEB", "Invalid font filename: %s", filename.c_str());
        break;
      }

      fontUpload.familyName = family.c_str();

      // Create a temporary FontInstaller for directory creation
      FontInstaller installer(sdFontSystem.registry());
      if (!installer.ensureFamilyDir(family.c_str())) {
        LOG_ERR("WEB", "Failed to create font family dir");
        break;
      }

      char path[128];
      FontInstaller::buildFontPath(family.c_str(), filename.c_str(), path, sizeof(path));
      fontUpload.filePath = path;

      if (!Storage.openFileForWrite("WEB", path, fontUpload.file)) {
        LOG_ERR("WEB", "Failed to open font file for write: %s", path);
        break;
      }

      fontUpload.valid = true;
      LOG_DBG("WEB", "Font upload started: %s -> %s", filename.c_str(), path);
      break;
    }

    case UPLOAD_FILE_WRITE: {
      if (dropUploadIfCancelled() || !fontUpload.valid) break;
      resetTaskWatchdogIfSubscribed();

      // Validate magic bytes on first chunk only
      if (!fontUpload.magicChecked && upload.currentSize >= 8) {
        if (memcmp(upload.buf, "CPFONT\0\0", 8) != 0) {
          LOG_ERR("WEB", "Invalid .cpfont magic bytes");
          fontUpload.valid = false;
          break;
        }
        fontUpload.magicChecked = true;
      }

      // Buffer writes for efficiency
      size_t remaining = upload.currentSize;
      const uint8_t* src = upload.buf;
      while (remaining > 0) {
        size_t space = FontUploadState::BUFFER_SIZE - fontUpload.bufferPos;
        size_t chunk = (remaining < space) ? remaining : space;
        memcpy(fontUpload.buffer + fontUpload.bufferPos, src, chunk);
        fontUpload.bufferPos += chunk;
        src += chunk;
        remaining -= chunk;

        if (fontUpload.bufferPos >= FontUploadState::BUFFER_SIZE) {
          fontUpload.file.write(fontUpload.buffer, fontUpload.bufferPos);
          fontUpload.bytesWritten += fontUpload.bufferPos;
          fontUpload.bufferPos = 0;
          resetTaskWatchdogIfSubscribed();
        }
      }
      break;
    }

    case UPLOAD_FILE_END: {
      // Flush remaining buffer
      if (fontUpload.valid && fontUpload.bufferPos > 0) {
        fontUpload.file.write(fontUpload.buffer, fontUpload.bufferPos);
        fontUpload.bytesWritten += fontUpload.bufferPos;
        fontUpload.bufferPos = 0;
      }
      if (fontUpload.file.isOpen()) {
        fontUpload.file.close();
      }

      if (!fontUpload.valid && !fontUpload.filePath.empty()) {
        Storage.remove(fontUpload.filePath.c_str());
      }

      LOG_DBG("WEB", "Font upload end: valid=%d, %zu bytes", fontUpload.valid, fontUpload.bytesWritten);
      break;
    }

    case UPLOAD_FILE_ABORTED: {
      if (fontUpload.file) {
        fontUpload.file.close();
      }
      if (!fontUpload.filePath.empty()) {
        Storage.remove(fontUpload.filePath.c_str());
      }
      fontUpload.valid = false;
      LOG_DBG("WEB", "Font upload aborted");
      break;
    }
  }
}

void CrossPointWebServer::handleFontUpload() {
  // Claimed once, as R-02 does for /upload: a POST with no file part never
  // reaches handleFontUploadData(), so it must not be answered with the
  // previous request's success (F-12).
  if (std::exchange(fontUpload.valid, false)) {
    sdFontSystem.markRegistryDirty();
    server->send(200, "application/json", "{\"ok\":true}");
    LOG_DBG("WEB", "Font upload complete: %s", fontUpload.filePath.c_str());
  } else {
    server->send(400, "application/json", "{\"error\":\"Invalid .cpfont file\"}");
  }
}

void CrossPointWebServer::handleFontDelete() {
  String body = server->arg("plain");
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, body);

  if (err || !doc["family"].is<const char*>()) {
    server->send(400, "application/json", "{\"error\":\"Invalid request\"}");
    return;
  }

  const char* familyName = doc["family"];
  for (const char* root : {SdCardFontRegistry::FONTS_DIR_HIDDEN, SdCardFontRegistry::FONTS_DIR_VISIBLE}) {
    const String dirPath = String(root) + "/" + familyName;
    if (webUploadIsWriting(dirPath.c_str())) {
      server->send(409, "application/json", "{\"error\":\"Upload in progress\"}");
      return;
    }
  }
  FontInstaller installer(sdFontSystem.registry());
  auto result = installer.deleteFamily(familyName);

  if (result == FontInstaller::Error::OK) {
    sdFontSystem.markRegistryDirty();
    server->send(200, "application/json", "{\"ok\":true}");
    LOG_DBG("WEB", "Deleted font family: %s", familyName);
  } else {
    server->send(500, "application/json", "{\"error\":\"Delete failed\"}");
    LOG_ERR("WEB", "Failed to delete font family: %s", familyName);
  }
}
