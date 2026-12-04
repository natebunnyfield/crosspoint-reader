#include "WebDAVHandler.h"

#ifndef CROSSPOINT_NO_DEVICE_FLASH
#include "PendingFirmware.h"
#endif

#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#include <strings.h>

#include <memory>
#include <new>

#include "CrossPointWebServer.h"
#include "DavPathDecode.h"
#include "util/BookCacheUtils.h"
#include "util/TaskWatchdog.h"

namespace {
constexpr const char* HIDDEN_ITEMS[] = {"System Volume Information", "XTCache"};

// RFC 1123 date format helper: "Sun, 06 Nov 1994 08:49:37 GMT"
// ESP32 doesn't have real-time clock set by default, so we use a fixed epoch date
// as a fallback. The date is not critical for WebDAV Class 1 operations.
const char* FIXED_DATE = "Thu, 01 Jan 2024 00:00:00 GMT";
}  // namespace

// ── RequestHandler interface ─────────────────────────────────────────────────

bool WebDAVHandler::canHandle(WebServer& server, HTTPMethod method, const String& uri) {
  (void)server;
  // Not the key store's preflight: CrossPointWebServer::handleNotFound refuses
  // it, so no other site's page can POST JSON to /api/keys. Claiming every
  // OPTIONS here is what answered it 200 (with enableCORS's Allow-* headers)
  // before; docs/keys-and-paste-2026-11-26.md, pass 3.
  if (method == HTTP_OPTIONS && uri == "/api/keys") return false;
  switch (method) {
    case HTTP_OPTIONS:
    case HTTP_PROPFIND:
    case HTTP_GET:
    case HTTP_HEAD:
    case HTTP_PUT:
    case HTTP_DELETE:
    case HTTP_MKCOL:
    case HTTP_MOVE:
    case HTTP_COPY:
    case HTTP_LOCK:
    case HTTP_UNLOCK:
      return true;
    default:
      return false;
  }
}

bool WebDAVHandler::canRaw(WebServer& server, const String& uri) {
  (void)uri;
  return server.method() == HTTP_PUT;
}

namespace {
// Where a PUT's bytes go until the upload is whole. "<name>.davtmp" beside the
// target, unless that would be longer than a name may be: the suffix is 7
// bytes, so a name of 249 to 255 characters, which the card can hold, used to
// fail on its own temp file (review 2026-11-27, R-11). Those get a short name
// made from a hash of the target instead. Counted in bytes, which is never
// fewer than the card's UTF-16 units, so the choice is safe on the card and on
// a host file system that counts bytes.
String putTempPathFor(const String& path) {
  constexpr size_t SUFFIX_LEN = 7;  // ".davtmp"
  const int lastSlash = path.lastIndexOf('/');
  const size_t nameLen = path.length() - static_cast<size_t>(lastSlash + 1);
  if (nameLen + SUFFIX_LEN <= FsHelpers::FAT_MAX_NAME_LENGTH) return path + ".davtmp";
  uint32_t hash = 2166136261u;  // FNV-1a
  for (size_t i = 0; i < path.length(); i++) {
    hash ^= static_cast<uint8_t>(path[i]);
    hash *= 16777619u;
  }
  char name[20];
  snprintf(name, sizeof(name), "%08x.davtmp", static_cast<unsigned>(hash));
  return path.substring(0, lastSlash + 1) + name;
}

String putFileName(const String& path) { return path.substring(path.lastIndexOf('/') + 1); }

String putFolder(const String& path) {
  const int lastSlash = path.lastIndexOf('/');
  return lastSlash > 0 ? path.substring(0, lastSlash) : String("/");
}
}  // namespace

void WebDAVHandler::failPut(const int status, const String& reason) {
  _putOk = false;
  _putStatus = status;
  _putError = reason;
  LOG_DBG("DAV", "PUT refused (%d): %s", status, reason.c_str());
}

// Between requests the state says "no body was received", so a PUT whose body
// never reached raw() (a multipart PUT skips it on the device) is answered
// with that and not with the previous PUT's result.
void WebDAVHandler::resetPut() {
  _putOk = false;
  _putExisted = false;
  _putStatus = 400;
  _putError = "";  // handlePut() reads empty as "no body was received"
  _putTempPath = "";
  _putBytes = 0;
}

void WebDAVHandler::raw(WebServer& server, const String& uri, HTTPRaw& raw) {
  (void)uri;
  if (raw.status == RAW_START) {
    if (_putFile) _putFile.close();
    resetPut();
    _putPath = getRequestPath(server);
    if (isProtectedPath(_putPath)) {
      failPut(403, "Forbidden");
      return;
    }
    // A chunked body (`cat x | curl -T - URL`) cannot be read: the server's
    // parser has no chunk support and, with no Content-Length, takes the body
    // as zero bytes long. This then ran RAW_START and RAW_END with nothing
    // between them, renamed the empty temporary file over the target and
    // answered 201, or 204 with an existing book replaced by 0 bytes (review
    // 2026-11-27). Refused before anything on the card is touched.
    // Transfer-Encoding is in collectHeaders for this.
    String transferEncoding = server.header("Transfer-Encoding");
    transferEncoding.toLowerCase();
    if (transferEncoding.indexOf("chunked") >= 0) {
      failPut(411,
              "A piped upload (chunked, no length) cannot be read, so nothing was written. "
              "Give curl the file by name: curl -T NAME http://ADDRESS/FOLDER/");
      return;
    }
    if (webUploadIsWriting(_putPath.c_str())) {
      failPut(423, webUploadLockMessage());
      return;
    }

    // Ensure parent directory exists
    int lastSlash = _putPath.lastIndexOf('/');
    if (lastSlash > 0) {
      String parentPath = _putPath.substring(0, lastSlash);
      if (!Storage.exists(parentPath.c_str())) {
        failPut(409, "Folder " + parentPath + " does not exist. Create it first (MKCOL), then upload");
        return;
      }
    }

    _putExisted = Storage.exists(_putPath.c_str());

    if (_putExisted) {
      HalFile existing = Storage.open(_putPath.c_str());
      if (existing && existing.isDirectory()) {
        existing.close();
        failPut(405, _putPath +
                         " is a folder. To upload into it, end the URL with a slash so the file name is added: "
                         "curl -T NAME http://ADDRESS/FOLDER/");
        return;
      }
      if (existing) existing.close();
    }

    // Over the limit under any counting, so it is refused before the body is
    // sent rather than at the rename after it.
    const FsHelpers::FatNameCheck nameCheck = FsHelpers::checkFatName(putFileName(_putPath));
    if (nameCheck.problem == FsHelpers::FatNameProblem::TooLong) {
      failPut(400, String(FsHelpers::describeFatNameProblem(nameCheck).c_str()));
      return;
    }

    // Write to a temp file to avoid destroying the original on failed upload
    _putTempPath = putTempPathFor(_putPath);
    Storage.remove(_putTempPath.c_str());
    if (Storage.openFileForWrite("DAV", _putTempPath, _putFile)) {
      _putOk = true;
    } else {
      const CreateFailure failure = explainCreateFailure(putFolder(_putPath), putFileName(_putPath));
      failPut(failure.status, failure.reason);
    }
    LOG_DBG("DAV", "PUT START: %s", _putPath.c_str());

  } else if (raw.status == RAW_WRITE) {
    if (_putFile && _putOk) {
      resetTaskWatchdogIfSubscribed();
      size_t written = _putFile.write(raw.buf, raw.currentSize);
      _putBytes += written;
      if (written != raw.currentSize) {
        char reason[112];
        snprintf(reason, sizeof(reason),
                 "Write to the card failed after %lu bytes (the card may be full). The upload was discarded",
                 static_cast<unsigned long>(_putBytes));
        failPut(500, reason);
      }
    }

  } else if (raw.status == RAW_END) {
    // close() writes the final size: a failed close must not replace the original.
    if (_putFile && !_putFile.close() && _putOk) {
      failPut(500, "Write to the card failed while closing the file. The upload was discarded");
    }
    if (_putOk) {
      if (_putExisted) Storage.remove(_putPath.c_str());
      HalFile tmp = Storage.open(_putTempPath.c_str());
      const bool renamed = tmp && tmp.rename(_putPath.c_str());
      if (tmp) tmp.close();
      if (!renamed) {
        // The bytes arrived; the card would not take the final name.
        const CreateFailure failure = explainCreateFailure(putFolder(_putPath), putFileName(_putPath));
        failPut(failure.status, failure.reason);
      }
    }
    if (!_putOk && !_putTempPath.isEmpty()) Storage.remove(_putTempPath.c_str());
    LOG_DBG("DAV", "PUT END: %u bytes, ok=%d", raw.totalSize, _putOk);

  } else if (raw.status == RAW_ABORTED) {
    if (_putFile) _putFile.close();
    if (!_putTempPath.isEmpty()) Storage.remove(_putTempPath.c_str());
    resetPut();
  }
}

bool WebDAVHandler::handle(WebServer& server, HTTPMethod method, const String& uri) {
  (void)uri;
  switch (method) {
    case HTTP_OPTIONS:
      handleOptions(server);
      return true;
    case HTTP_PROPFIND:
      handlePropfind(server);
      return true;
    case HTTP_GET:
      handleGet(server);
      return true;
    case HTTP_HEAD:
      handleHead(server);
      return true;
    case HTTP_PUT:
      handlePut(server);
      return true;
    case HTTP_DELETE:
      handleDelete(server);
      return true;
    case HTTP_MKCOL:
      handleMkcol(server);
      return true;
    case HTTP_MOVE:
      handleMove(server);
      return true;
    case HTTP_COPY:
      handleCopy(server);
      return true;
    case HTTP_LOCK:
      handleLock(server);
      return true;
    case HTTP_UNLOCK:
      handleUnlock(server);
      return true;
    default:
      return false;
  }
}

// ── OPTIONS ──────────────────────────────────────────────────────────────────

void WebDAVHandler::handleOptions(WebServer& s) {
  s.sendHeader("DAV", "1");
  s.sendHeader("Allow",
               "OPTIONS, GET, HEAD, PUT, DELETE, "
               "PROPFIND, MKCOL, MOVE, COPY, LOCK, UNLOCK");
  s.sendHeader("MS-Author-Via", "DAV");
  s.send(200);
  LOG_DBG("DAV", "OPTIONS %s", s.uri().c_str());
}

// ── PROPFIND ─────────────────────────────────────────────────────────────────

void WebDAVHandler::handlePropfind(WebServer& s) {
  String path = getRequestPath(s);
  int depth = getDepth(s);

  LOG_DBG("DAV", "PROPFIND %s depth=%d", path.c_str(), depth);

  // Every other method refuses a protected path; PROPFIND listed one when asked
  // for it by name (e.g. PROPFIND /System Volume Information).
  if (isProtectedPath(path)) {
    s.send(403, "text/plain", "Forbidden");
    return;
  }

  // Check if path exists
  if (!Storage.exists(path.c_str()) && path != "/") {
    s.send(404, "text/plain", "Not Found");
    return;
  }

  HalFile root = Storage.open(path.c_str());
  if (!root) {
    if (path == "/") {
      // Root should always work — send minimal response
      s.setContentLength(CONTENT_LENGTH_UNKNOWN);
      s.send(207, "application/xml; charset=\"utf-8\"", "");
      s.sendContent(
          "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
          "<D:multistatus xmlns:D=\"DAV:\">\n");
      sendPropEntry(s, "/", true, 0, FIXED_DATE);
      s.sendContent("</D:multistatus>\n");
      s.sendContent("");
      return;
    }
    s.send(500, "text/plain", "Failed to open");
    return;
  }

  bool isDir = root.isDirectory();

  s.setContentLength(CONTENT_LENGTH_UNKNOWN);
  s.send(207, "application/xml; charset=\"utf-8\"", "");
  s.sendContent(
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
      "<D:multistatus xmlns:D=\"DAV:\">\n");

  // Entry for the resource itself
  if (isDir) {
    sendPropEntry(s, path, true, 0, FIXED_DATE);
  } else {
    sendPropEntry(s, path, false, root.size(), FIXED_DATE);
    root.close();
    s.sendContent("</D:multistatus>\n");
    s.sendContent("");
    return;
  }

  // If depth > 0 and it's a directory, list children
  if (depth > 0) {
    HalFile file = root.openNextFile();
    char name[500];
    while (file) {
      file.getName(name, sizeof(name));
      String fileName(name);

      // Skip protected items (see isProtectedPath). Dot-entries are listed:
      // /.crosspoint and /.fonts are user data that sync clients must see to
      // mirror and prune them.
      bool shouldHide = false;
      for (const auto* item : HIDDEN_ITEMS) {
        if (fileName.equals(item)) {
          shouldHide = true;
          break;
        }
      }

      if (!shouldHide) {
        String childPath = path;
        if (!childPath.endsWith("/")) childPath += "/";
        childPath += fileName;

        if (file.isDirectory()) {
          sendPropEntry(s, childPath, true, 0, FIXED_DATE);
        } else {
          sendPropEntry(s, childPath, false, file.size(), FIXED_DATE);
        }
      }

      file.close();
      yield();
      resetTaskWatchdogIfSubscribed();
      file = root.openNextFile();
    }
  }

  root.close();
  s.sendContent("</D:multistatus>\n");
  s.sendContent("");
}

void WebDAVHandler::sendPropEntry(WebServer& s, const String& path, bool isDir, size_t size,
                                  const String& lastModified) const {
  String href;
  urlEncodePath(path, href);
  // Ensure directory hrefs end with /
  if (isDir && !href.endsWith("/")) href += "/";

  String xml = "<D:response><D:href>";
  xml += href;
  xml += "</D:href><D:propstat><D:prop>";

  if (isDir) {
    xml += "<D:resourcetype><D:collection/></D:resourcetype>";
  } else {
    xml += "<D:resourcetype/>";
    xml += "<D:getcontentlength>";
    xml += String(size);
    xml += "</D:getcontentlength>";
    String mime = getMimeType(path);
    xml += "<D:getcontenttype>";
    xml += mime;
    xml += "</D:getcontenttype>";
  }

  xml += "<D:getlastmodified>";
  xml += lastModified;
  xml += "</D:getlastmodified>";

  xml += "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>\n";

  s.sendContent(xml);
}

// ── GET ──────────────────────────────────────────────────────────────────────

void WebDAVHandler::handleGet(WebServer& s) {
  String path = getRequestPath(s);
  LOG_DBG("DAV", "GET %s", path.c_str());

  if (isProtectedPath(path)) {
    s.send(403, "text/plain", "Forbidden");
    return;
  }

  if (!Storage.exists(path.c_str())) {
    s.send(404, "text/plain", "Not Found");
    return;
  }

  HalFile file = Storage.open(path.c_str());
  if (!file) {
    s.send(500, "text/plain", "Failed to open file");
    return;
  }
  if (file.isDirectory()) {
    file.close();
    // For directories, return a PROPFIND-like response or redirect
    s.send(405, "text/plain", "Method Not Allowed");
    return;
  }

  String contentType = getMimeType(path);

  // Stream the body through a transient heap buffer, the shape
  // CrossPointWebServer::handleDownload uses. This was `client.write(file)`,
  // which does not stream: HalFile is a Print, not a Stream, so the only
  // overload that call could bind was write(uint8_t), reached through
  // HalFile's operator bool -- one byte, value 0x01, then the connection sat
  // until the keep-alive closed it. Every WebDAV GET of a file answered that
  // way, with a truthful Content-Length in front of it.
  //
  // Heap rather than stack for the 4 KB buffer (handleDownload's note: this
  // frame runs on the 8 KB loopTask stack under the request-parse frames),
  // allocated before the headers go out so an OOM can still be a 500.
  // Declared with the explicit pointer type rather than through
  // makeUniqueNoThrow: cppcheck cannot see through that template's return
  // type, takes buffer.get() for a void* and flags the pointer arithmetic
  // below as undefined (arithOperationsOnVoidPointer). handleDownload's
  // spelling passes the same check.
  constexpr size_t chunkSize = 4096;
  auto buffer = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[chunkSize]);
  if (!buffer) {
    LOG_ERR("DAV", "OOM: %u bytes for GET buffer", static_cast<unsigned>(chunkSize));
    file.close();
    s.send(500, "text/plain", "Out of memory");
    return;
  }

  s.setContentLength(file.size());
  s.send(200, contentType.c_str(), "");

  NetworkClient client = s.client();
  bool ok = true;
  while (ok && file.available()) {
    const int result = file.read(buffer.get(), chunkSize);
    if (result <= 0) break;
    const size_t bytesRead = static_cast<size_t>(result);
    size_t totalWritten = 0;
    while (totalWritten < bytesRead) {
      resetTaskWatchdogIfSubscribed();
      const size_t wrote = client.write(buffer.get() + totalWritten, bytesRead - totalWritten);
      if (wrote == 0) {
        ok = false;
        break;
      }
      totalWritten += wrote;
    }
  }
  client.clear();
  file.close();
}

// ── HEAD ─────────────────────────────────────────────────────────────────────

void WebDAVHandler::handleHead(WebServer& s) {
  String path = getRequestPath(s);
  LOG_DBG("DAV", "HEAD %s", path.c_str());

  if (isProtectedPath(path)) {
    s.send(403, "text/plain", "");
    return;
  }

  if (!Storage.exists(path.c_str())) {
    s.send(404, "text/plain", "");
    return;
  }

  HalFile file = Storage.open(path.c_str());
  if (!file) {
    s.send(500, "text/plain", "");
    return;
  }

  if (file.isDirectory()) {
    file.close();
    s.send(200, "text/html", "");
    return;
  }

  String contentType = getMimeType(path);
  s.setContentLength(file.size());
  s.send(200, contentType.c_str(), "");
  file.close();
}

// ── PUT ──────────────────────────────────────────────────────────────────────

void WebDAVHandler::handlePut(WebServer& s) {
  // Body was already received via canRaw/raw callbacks
  String path = getRequestPath(s);
  LOG_DBG("DAV", "PUT %s", path.c_str());

  if (isProtectedPath(path)) {
    resetPut();
    s.send(403, "text/plain", "Forbidden");
    return;
  }

  // raw() has already removed its temp file on every failure. The result is
  // claimed once and cleared (resetPut), so the next PUT cannot inherit it.
  if (!_putOk) {
    const int status = _putStatus;
    const String reason =
        _putError.isEmpty()
            ? String("Nothing was uploaded: the PUT had no plain body. Send the file itself, as curl -T NAME URL does")
            : _putError;
    resetPut();
    s.send(status, "text/plain; charset=utf-8", reason);
    return;
  }

  const bool existed = _putExisted;
  resetPut();
  clearBookCache(path.c_str());
  sleepImageChanged(path.c_str());
  s.send(existed ? 204 : 201);
  LOG_DBG("DAV", "PUT complete: %s", path.c_str());

  // A .bin landing in /firmware/ is an update request. Record it and let the
  // file-transfer activity offer it -- do NOT flash here. The response above
  // has only just been queued, and flashing ends in a reboot: doing it inline
  // drops the connection mid-request, so the sender cannot distinguish a failed
  // upload from a successful one. See PendingFirmware.h.
#ifndef CROSSPOINT_NO_DEVICE_FLASH
  const std::string finalPath(path.c_str());
  if (pending_firmware::isUpdatePath(finalPath)) {
    LOG_INF("DAV", "firmware image uploaded, awaiting confirmation: %s", finalPath.c_str());
    pending_firmware::set(finalPath.c_str());
  }
#endif
}

// ── DELETE ───────────────────────────────────────────────────────────────────

void WebDAVHandler::handleDelete(WebServer& s) {
  String path = getRequestPath(s);
  LOG_DBG("DAV", "DELETE %s", path.c_str());

  if (path == "/" || path.isEmpty()) {
    s.send(403, "text/plain", "Cannot delete root");
    return;
  }

  if (isProtectedPath(path)) {
    s.send(403, "text/plain", "Forbidden");
    return;
  }

  if (!Storage.exists(path.c_str())) {
    s.send(404, "text/plain", "Not Found");
    return;
  }

  if (webUploadIsWriting(path.c_str())) {
    s.send(423, "text/plain", "Locked: upload in progress");
    return;
  }

  HalFile file = Storage.open(path.c_str());
  if (!file) {
    s.send(500, "text/plain", "Failed to open");
    return;
  }

  if (file.isDirectory()) {
    // Check if directory is empty
    HalFile entry = file.openNextFile();
    if (entry) {
      entry.close();
      file.close();
      s.send(409, "text/plain", "Directory not empty");
      return;
    }
    file.close();
    if (Storage.rmdir(path.c_str())) {
      s.send(204);
    } else {
      s.send(500, "text/plain", "Failed to remove directory");
    }
  } else {
    file.close();
    clearBookCache(path.c_str());
    if (Storage.remove(path.c_str())) {
      sleepImageChanged(path.c_str());
      s.send(204);
    } else {
      s.send(500, "text/plain", "Failed to delete file");
    }
  }
}

// ── MKCOL ────────────────────────────────────────────────────────────────────

void WebDAVHandler::handleMkcol(WebServer& s) {
  String path = getRequestPath(s);
  LOG_DBG("DAV", "MKCOL %s", path.c_str());

  if (isProtectedPath(path)) {
    s.send(403, "text/plain", "Forbidden");
    return;
  }

  // MKCOL must not have a body (RFC 4918)
  if (s.clientContentLength() > 0) {
    s.send(415, "text/plain", "Unsupported Media Type");
    return;
  }

  if (Storage.exists(path.c_str())) {
    s.send(405, "text/plain", "Already exists");
    return;
  }

  // Check parent exists
  int lastSlash = path.lastIndexOf('/');
  if (lastSlash > 0) {
    String parentPath = path.substring(0, lastSlash);
    if (!parentPath.isEmpty() && !Storage.exists(parentPath.c_str())) {
      s.send(409, "text/plain", "Parent directory does not exist");
      return;
    }
  }

  if (Storage.mkdir(path.c_str())) {
    s.send(201);
    LOG_DBG("DAV", "Created directory: %s", path.c_str());
  } else {
    s.send(500, "text/plain", "Failed to create directory");
  }
}

// ── MOVE ─────────────────────────────────────────────────────────────────────

void WebDAVHandler::handleMove(WebServer& s) {
  String srcPath = getRequestPath(s);
  String dstPath = getDestinationPath(s);
  bool overwrite = getOverwrite(s);

  LOG_DBG("DAV", "MOVE %s -> %s (overwrite=%d)", srcPath.c_str(), dstPath.c_str(), overwrite);

  if (srcPath == "/" || srcPath.isEmpty()) {
    s.send(403, "text/plain", "Cannot move root");
    return;
  }

  if (isProtectedPath(srcPath) || isProtectedPath(dstPath)) {
    s.send(403, "text/plain", "Forbidden");
    return;
  }

  if (dstPath.isEmpty()) {
    s.send(400, "text/plain", "Missing Destination header");
    return;
  }

  if (srcPath == dstPath) {
    s.send(204);
    return;
  }

  // A folder moved into its own subtree. SdFat's rename does not check: it
  // re-parents the folder under one of its own descendants and rewrites its
  // ".." to point there, which detaches the whole subtree from the root as a
  // directory loop -- unreachable, never freed, and an infinite walk for any
  // tool that follows it (2026-10-04 card: a self-nested ".../styles/..."
  // chain). Compared case-insensitively, because FAT names are; the same path
  // in another case is the case-only rename below, not a move inside itself.
  if (FsHelpers::isSameOrInside(dstPath.c_str(), srcPath.c_str()) &&
      !FsHelpers::isSameFatPath(dstPath.c_str(), srcPath.c_str())) {
    s.send(409, "text/plain", "Cannot move a folder into itself");
    return;
  }

  if (webUploadIsWriting(srcPath.c_str()) || webUploadIsWriting(dstPath.c_str())) {
    s.send(423, "text/plain", "Locked: upload in progress");
    return;
  }

  if (!Storage.exists(srcPath.c_str())) {
    s.send(404, "text/plain", "Source not found");
    return;
  }

  // Check destination parent exists
  int lastSlash = dstPath.lastIndexOf('/');
  if (lastSlash > 0) {
    String parentPath = dstPath.substring(0, lastSlash);
    if (!parentPath.isEmpty() && !Storage.exists(parentPath.c_str())) {
      s.send(409, "text/plain", "Destination parent does not exist");
      return;
    }
  }

  // A case-only rename (Case.txt -> case.txt): on a case-insensitive
  // filesystem -- the card's FAT, a Mac's APFS -- the destination "exists"
  // because it IS the source, and the overwrite below removed it, then failed
  // to open it: 500, source gone (network hunt 2026-09-04). Renamed through
  // a temporary name instead, and never treated as an overwrite.
  // Compared as the card compares names (Unicode case folding, not just
  // ASCII): "/Café" -> "/CAFÉ" through strcasecmp read as a different name,
  // took the overwrite branch, and removed the source.
  const bool caseOnly = FsHelpers::isSameFatPath(srcPath.c_str(), dstPath.c_str());
  bool dstExists = !caseOnly && Storage.exists(dstPath.c_str());
  if (dstExists && !overwrite) {
    s.send(412, "text/plain", "Destination exists and Overwrite is F");
    return;
  }

  if (dstExists) {
    Storage.remove(dstPath.c_str());
  }

  clearBookCache(srcPath.c_str());
  bool success = false;
  if (caseOnly) {
    // Rename through a temporary so the case-insensitive filesystem does not
    // see the destination as already-existing (it IS the source). The temp
    // name carries millis() so it will not collide with a real user file --
    // and if one somehow sits there, refuse rather than delete it (static
    // review 2026-09-04: an unconditional remove destroyed an unrelated file).
    const String tmpPath = dstPath + ".casemove-" + String(millis());
    if (Storage.exists(tmpPath.c_str())) {
      s.send(500, "text/plain", "Move temp path is occupied");
      return;
    }
    if (Storage.rename(srcPath.c_str(), tmpPath.c_str())) {
      success = Storage.rename(tmpPath.c_str(), dstPath.c_str());
      // The second leg failed: put the source back rather than orphaning it
      // at the temp path (the old single-rename left the source intact).
      if (!success) Storage.rename(tmpPath.c_str(), srcPath.c_str());
    }
  } else {
    HalFile file = Storage.open(srcPath.c_str());
    if (!file) {
      s.send(500, "text/plain", "Failed to open source");
      return;
    }
    success = file.rename(dstPath.c_str());
    file.close();
  }

  if (success) {
    sleepImageChanged(dstPath.c_str());
    s.send(dstExists ? 204 : 201);
  } else {
    s.send(500, "text/plain", "Move failed");
  }
}

// ── COPY ─────────────────────────────────────────────────────────────────────

void WebDAVHandler::handleCopy(WebServer& s) {
  String srcPath = getRequestPath(s);
  String dstPath = getDestinationPath(s);
  bool overwrite = getOverwrite(s);

  LOG_DBG("DAV", "COPY %s -> %s (overwrite=%d)", srcPath.c_str(), dstPath.c_str(), overwrite);

  if (isProtectedPath(srcPath) || isProtectedPath(dstPath)) {
    s.send(403, "text/plain", "Forbidden");
    return;
  }

  if (dstPath.isEmpty()) {
    s.send(400, "text/plain", "Missing Destination header");
    return;
  }

  if (srcPath == dstPath) {
    s.send(204);
    return;
  }

  // Case-only copy (A.txt -> a.txt): on FAT the destination IS the source, so
  // the overwrite below removed the source and then re-created it empty while
  // srcFile still read the freed clusters the new file was being written into.
  if (FsHelpers::isSameFatPath(srcPath.c_str(), dstPath.c_str())) {
    s.send(403, "text/plain", "Source and destination are the same file");
    return;
  }

  if (webUploadIsWriting(dstPath.c_str())) {
    s.send(423, "text/plain", "Locked: upload in progress");
    return;
  }

  if (!Storage.exists(srcPath.c_str())) {
    s.send(404, "text/plain", "Source not found");
    return;
  }

  HalFile srcFile = Storage.open(srcPath.c_str());
  if (!srcFile) {
    s.send(500, "text/plain", "Failed to open source");
    return;
  }

  if (srcFile.isDirectory()) {
    srcFile.close();
    s.send(403, "text/plain", "Cannot copy directories");
    return;
  }

  // Check destination parent exists
  int lastSlash = dstPath.lastIndexOf('/');
  if (lastSlash > 0) {
    String parentPath = dstPath.substring(0, lastSlash);
    if (!parentPath.isEmpty() && !Storage.exists(parentPath.c_str())) {
      srcFile.close();
      s.send(409, "text/plain", "Destination parent does not exist");
      return;
    }
  }

  // The 4KB copy buffer below was a stack array, which made this frame 4224
  // bytes (measured with -fstack-usage on the riscv32 target) — 16x the
  // 256-byte limit in the Resource Protocol, and over half of the stack it runs
  // on: WebDAV methods are dispatched from the Arduino loopTask, whose stack is
  // 8192 bytes, with the WebServer request-parse frames already on it and two
  // sets of HalStorage/SdFat/FATFS read+write frames still to come underneath.
  //
  // One transient heap block per COPY instead. This is not a hot path: the SD
  // read plus SD write of each 4KB chunk dwarfs the allocation, which happens
  // once per request, not per chunk. unique_ptr frees it on every return path.
  // Allocated here — before the destination is removed/created below — so an OOM
  // fails the request the same way the checks above do, without leaving a
  // truncated destination behind.
  constexpr size_t copyChunkSize = 4096;
  auto buf = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[copyChunkSize]);
  if (!buf) {
    LOG_ERR("DAV", "OOM: %d bytes for copy buffer", static_cast<int>(copyChunkSize));
    srcFile.close();
    s.send(500, "text/plain", "Copy failed - out of memory");
    return;
  }

  bool dstExists = Storage.exists(dstPath.c_str());
  if (dstExists && !overwrite) {
    srcFile.close();
    s.send(412, "text/plain", "Destination exists and Overwrite is F");
    return;
  }

  if (dstExists) {
    Storage.remove(dstPath.c_str());
  }

  HalFile dstFile;
  if (!Storage.openFileForWrite("DAV", dstPath, dstFile)) {
    srcFile.close();
    s.send(500, "text/plain", "Failed to create destination");
    return;
  }

  // Streaming copy with the 4KB heap buffer allocated above
  bool copyOk = true;
  while (srcFile.available()) {
    resetTaskWatchdogIfSubscribed();
    int bytesRead = srcFile.read(buf.get(), copyChunkSize);
    if (bytesRead <= 0) {
      copyOk = bytesRead == 0;  // read() returns -1 on an SD error
      break;
    }
    size_t written = dstFile.write(buf.get(), bytesRead);
    if (written != (size_t)bytesRead) {
      copyOk = false;
      break;
    }
  }

  srcFile.close();
  dstFile.close();

  if (copyOk) {
    sleepImageChanged(dstPath.c_str());
    if (dstExists) clearBookCache(dstPath.c_str());  // the old book's cache does not match the new content
    s.send(dstExists ? 204 : 201);
  } else {
    Storage.remove(dstPath.c_str());
    s.send(500, "text/plain", "Copy failed - disk full?");
  }
}

// ── LOCK / UNLOCK (dummy for client compatibility) ───────────────────────────

void WebDAVHandler::handleLock(WebServer& s) {
  String path = getRequestPath(s);
  LOG_DBG("DAV", "LOCK %s (dummy)", path.c_str());

  // Return a dummy lock token for client compatibility
  String xml =
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
      "<D:prop xmlns:D=\"DAV:\">\n"
      "<D:lockdiscovery><D:activelock>\n"
      "<D:locktype><D:write/></D:locktype>\n"
      "<D:lockscope><D:exclusive/></D:lockscope>\n"
      "<D:depth>infinity</D:depth>\n"
      "<D:owner><D:href>crosspoint</D:href></D:owner>\n"
      "<D:timeout>Second-3600</D:timeout>\n"
      "<D:locktoken><D:href>urn:uuid:dummy-lock-token</D:href></D:locktoken>\n"
      "<D:lockroot><D:href>/</D:href></D:lockroot>\n"
      "</D:activelock></D:lockdiscovery>\n"
      "</D:prop>\n";

  s.sendHeader("Lock-Token", "<urn:uuid:dummy-lock-token>");
  s.send(200, "application/xml; charset=\"utf-8\"", xml);
}

void WebDAVHandler::handleUnlock(WebServer& s) {
  LOG_DBG("DAV", "UNLOCK %s (dummy)", s.uri().c_str());
  s.send(204);
}

// ── Utility functions ────────────────────────────────────────────────────────

String WebDAVHandler::getRequestPath(WebServer& s) const {
  String uri = s.uri();
  // Not WebServer::urlDecode: that is the form decoder, where '+' is a space.
  // In a path '+' is itself, and PROPFIND lists it so (DavPathDecode.h).
  const std::string decoded = davpath::decode(uri.c_str());

  // Normalize using FsHelpers. c_str(): a decoded NUL ends the path here, as
  // it did when this was an Arduino String.
  std::string normalized = FsHelpers::normalisePath(decoded.c_str());
  String result = normalized.c_str();

  if (result.isEmpty()) return "/";
  if (!result.startsWith("/")) result = "/" + result;

  // Remove trailing slash unless root
  if (result.length() > 1 && result.endsWith("/")) {
    result = result.substring(0, result.length() - 1);
  }

  return result;
}

String WebDAVHandler::getDestinationPath(WebServer& s) const {
  String dest = s.header("Destination");
  if (dest.isEmpty()) return "";

  // Extract path from full URL: http://host/path -> /path
  // Find the third slash (after http://)
  int schemeEnd = dest.indexOf("://");
  if (schemeEnd >= 0) {
    int pathStart = dest.indexOf('/', schemeEnd + 3);
    if (pathStart >= 0) {
      dest = dest.substring(pathStart);
    } else {
      dest = "/";
    }
  }

  const std::string decoded = davpath::decode(dest.c_str());
  std::string normalized = FsHelpers::normalisePath(decoded.c_str());
  String result = normalized.c_str();

  if (result.isEmpty()) return "/";
  if (!result.startsWith("/")) result = "/" + result;

  // Remove trailing slash unless root
  if (result.length() > 1 && result.endsWith("/")) {
    result = result.substring(0, result.length() - 1);
  }

  return result;
}

void WebDAVHandler::urlEncodePath(const String& path, String& out) const {
  out = "";
  for (unsigned int i = 0; i < path.length(); i++) {
    char c = path.charAt(i);
    if (c == '/') {
      out += '/';
    } else if (c == ' ') {
      out += "%20";
    } else if (c == '%') {
      out += "%25";
    } else if (c == '#') {
      out += "%23";
    } else if (c == '?') {
      out += "%3F";
    } else if (c == '&') {
      out += "%26";
    } else if ((uint8_t)c > 127) {
      // Encode non-ASCII bytes
      char hex[4];
      snprintf(hex, sizeof(hex), "%%%02X", (uint8_t)c);
      out += hex;
    } else {
      out += c;
    }
  }
}

bool WebDAVHandler::isProtectedPath(const String& path) const {
  // Check every segment of the path, not just the last one, so
  // e.g. /System Volume Information/foo is caught too.
  //
  // Dot-paths are deliberately NOT protected here: /.crosspoint (settings,
  // progress, caches) and /.fonts are user data on this firmware, and a full
  // card mirror (rclone sync over WebDAV) must be able to list, write and
  // delete them. Only HIDDEN_ITEMS — artifacts owned by Windows and the stock
  // firmware — stay off-limits, and PROPFIND hides them so sync clients never
  // see them and never try to prune them.
  int start = 0;
  while (start < (int)path.length()) {
    if (path.charAt(start) == '/') {
      start++;
      continue;
    }
    int end = path.indexOf('/', start);
    if (end == -1) end = path.length();

    // As the card reads it, so "XTCache." is caught too (F-07).
    const std::string_view stored = FsHelpers::cardName({path.c_str() + start, static_cast<size_t>(end - start)});
    for (const auto* item : HIDDEN_ITEMS) {
      if (stored == item) return true;
    }

    start = end + 1;
  }

  return false;
}

int WebDAVHandler::getDepth(WebServer& s) const {
  String depth = s.header("Depth");
  if (depth == "0") return 0;
  if (depth == "1") return 1;
  // "infinity" or missing → treat as 1 (Class 1 servers don't need to support infinity)
  return 1;
}

bool WebDAVHandler::getOverwrite(WebServer& s) const {
  String ow = s.header("Overwrite");
  if (ow == "F" || ow == "f") return false;
  return true;  // Default is T
}

String WebDAVHandler::getMimeType(const String& path) const {
  if (FsHelpers::hasEpubExtension(path)) return "application/epub+zip";
  if (FsHelpers::checkFileExtension(path, ".pdf")) return "application/pdf";
  if (FsHelpers::hasTxtExtension(path)) return "text/plain";
  if (FsHelpers::checkFileExtension(path, ".html") || FsHelpers::checkFileExtension(path, ".htm")) return "text/html";
  if (FsHelpers::checkFileExtension(path, ".css")) return "text/css";
  if (FsHelpers::checkFileExtension(path, ".js")) return "application/javascript";
  if (FsHelpers::checkFileExtension(path, ".json")) return "application/json";
  if (FsHelpers::checkFileExtension(path, ".xml")) return "application/xml";
  if (FsHelpers::hasJpgExtension(path)) return "image/jpeg";
  if (FsHelpers::hasPngExtension(path)) return "image/png";
  if (FsHelpers::hasGifExtension(path)) return "image/gif";
  if (FsHelpers::checkFileExtension(path, ".svg")) return "image/svg+xml";
  if (FsHelpers::checkFileExtension(path, ".zip")) return "application/zip";
  if (FsHelpers::checkFileExtension(path, ".gz")) return "application/gzip";
  return "application/octet-stream";
}
