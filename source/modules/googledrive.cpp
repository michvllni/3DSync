#include "googledrive.h"

#include "../utils/debug.h"
#include "../utils/fsutil.h"
#include "../utils/hash.h"
#include "../utils/json.h"
#include "../utils/pathutil.h"
#include "remoteparse.h"
#include "../sync/syncengine.h"
#include <3ds.h>
#include <errno.h>
#include <stdio.h>
#include <time.h>
#include <string.h>
#include <sys/stat.h>

GoogleDrive::GoogleDrive(const std::string &clientId, const std::string &clientSecret,
                         const std::string &refreshToken, const std::string &folderId,
                         const std::string &directToken)
    : _token(directToken), _clientId(clientId), _clientSecret(clientSecret),
      _refreshToken(refreshToken), _folderId(folderId), _uploadCount(0),
      _fatalError(false), _listStopped(false)
{
}

bool GoogleDrive::ensureToken()
{
    // Always refresh when a refresh token is available — direct tokens (legacy
    // 'token=' INI field) expire after 1 hour and must not be reused blindly.
    if (!_refreshToken.empty())
        return _refreshAccessToken();
    return !_token.empty();
}

bool GoogleDrive::upload(std::map<std::pair<std::string, std::string>, std::vector<std::string>> paths,
                         SyncUi &ui)
{
    if (!ensureToken())
    {
        printf("Cannot upload: no Google Drive access token.\n");
        return false;
    }

    for (auto item : paths)
    {
        // Determine the target Drive folder for this path group.
        // The name (item.first.second) is used as a subfolder on Drive;
        // if empty, files land directly in _folderId (or Drive root).
        std::string groupName = item.first.second;
        std::string targetFolderId = _folderId.empty() ? "root" : _folderId;
        if (!groupName.empty())
        {
            size_t start = 0;
            while (start < groupName.size())
            {
                size_t end = groupName.find('/', start);
                if (end == std::string::npos)
                    end = groupName.size();
                std::string segment = groupName.substr(start, end - start);
                if (!segment.empty())
                {
                    std::string segId = _findOrCreateFolder(segment, targetFolderId);
                    if (segId.empty())
                        break; // keep whatever level we reached
                    targetFolderId = segId;
                }
                start = end + 1;
            }
        }

        for (auto path : item.second)
        {
            // Asked of the UI rather than read from the buttons here: the sync
            // runs on a worker thread, and only the UI thread may scan input.
            if (ui.cancelRequested())
            {
                printf("Upload cancelled by user\n");
                return false;
            }

            std::string localPath = item.first.first + path;
            printf("Uploading %s to Google Drive\n", localPath.c_str());
            FILE *file = fopen(localPath.c_str(), "rb");
            if (file == NULL)
            {
                printf("Failed to open %s: %s\n", localPath.c_str(), strerror(errno));
                continue;
            }
            debugf("legacy upload %s -> folder %s\n", localPath.c_str(),
                   targetFolderId.c_str());

            std::string fileContents = _readFile(file);
            std::string boundary = "3DSyncGoogleDriveBoundary" + std::to_string(_uploadCount++);
            while (fileContents.find(boundary) != std::string::npos)
            {
                boundary += "x";
            }
            // File is placed inside the group folder; use only its own name (flat).
            std::string fileName = _driveFileName(path);
            std::string metadata = "{\"name\":\"" + _jsonEscape(fileName) + "\"";
            if (!targetFolderId.empty())
            {
                metadata += ",\"parents\":[\"" + _jsonEscape(targetFolderId) + "\"]";
            }
            metadata += "}";

            std::string body = "--" + boundary + "\r\n";
            body += "Content-Type: application/json; charset=UTF-8\r\n\r\n";
            body += metadata + "\r\n";
            body += "--" + boundary + "\r\n";
            body += "Content-Type: application/octet-stream\r\n\r\n";
            body += fileContents;
            body += "\r\n--" + boundary + "--\r\n";

            std::string auth("Authorization: Bearer " + _token);
            std::string contentType("Content-Type: multipart/related; boundary=" + boundary);
            struct curl_slist *headers = NULL;
            headers = curl_slist_append(headers, auth.c_str());
            headers = curl_slist_append(headers, contentType.c_str());
            headers = curl_slist_append(headers, "Expect:");
            _curl.setURL(std::string("https://www.googleapis.com/upload/drive/v3/files?uploadType=multipart"));
            _curl.setHeaders(headers);
            _curl.setPostData(body);
            if (_performWithRetry() != 0)
            {
                printf("Google Drive upload failed for %s\n", localPath.c_str());
                debugf("  HTTP %ld\n", _curl.getStatusCode());
            }
            curl_slist_free_all(headers);
            fclose(file);
            printf("\n");

            if (hasFatalError())
                return false;
        }
    }

    return true;
}

std::string GoogleDrive::_findOrCreateFolder(const std::string &name, const std::string &parentId)
{
    if (_fatalError)
        return "";

    std::string cacheKey = parentId + "/" + name;
    auto it = _folderCache.find(cacheKey);
    if (it != _folderCache.end())
        return it->second;

    // Escape single quotes in the name for Drive query language
    std::string safeName = name;
    size_t pos = 0;
    while ((pos = safeName.find('\'', pos)) != std::string::npos)
    {
        safeName.replace(pos, 1, "\\'");
        pos += 2;
    }

    std::string query = "name='" + safeName + "'"
                                              " and mimeType='application/vnd.google-apps.folder'"
                                              " and '" +
                        parentId + "' in parents"
                                   " and trashed=false";
    std::string url = "https://www.googleapis.com/drive/v3/files"
                      "?fields=files(id)&q=" +
                      _urlEncode(query);

    std::string auth = "Authorization: Bearer " + _token;
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, auth.c_str());
    _curl.setURL(url);
    _curl.setHeaders(headers);
    _curl.resetToGet();
    int result = _performWithRetry();
    curl_slist_free_all(headers);

    std::string folderId;
    if (result == 0)
        folderId = _extractJsonString(_curl.getResponse(), "id");
    else
        debugf("folder search for '%s' failed (%d), assuming it is missing\n",
               name.c_str(), result);

    if (folderId.empty())
    {
        // Not found (or search failed) — create it
        printf("Creating Drive folder: %s\n", name.c_str());
        std::string body = "{\"name\":\"" + _jsonEscape(name) + "\""
                                                                ",\"mimeType\":\"application/vnd.google-apps.folder\""
                                                                ",\"parents\":[\"" +
                           _jsonEscape(parentId) + "\"]}";

        headers = NULL;
        headers = curl_slist_append(headers, auth.c_str());
        headers = curl_slist_append(headers, "Content-Type: application/json");
        _curl.setURL("https://www.googleapis.com/drive/v3/files");
        _curl.setHeaders(headers);
        _curl.setPostData(body);
        result = _performWithRetry();
        curl_slist_free_all(headers);

        if (result == 0)
        {
            folderId = _extractJsonString(_curl.getResponse(), "id");
            if (folderId.empty())
                debugBody("create folder response", _curl.getResponse());
        }
        else
            debugf("creating folder '%s' failed (%d)\n", name.c_str(), result);
    }

    if (folderId.empty())
    {
        printf("Warning: Drive folder '%s'\n", name.c_str());
        printf("  could not be found or created; uploading\n");
        printf("  to its parent folder instead.\n");
        // The failure is cached like a success, so every later file under this
        // folder silently lands in the parent without another warning.
        debugf("caching '%s' as unresolved for the rest of the run\n",
               cacheKey.c_str());
    }

    _folderCache[cacheKey] = folderId;
    return folderId;
}

bool GoogleDrive::_refreshAccessToken()
{
    printf("Refreshing Google Drive access token...\n");
    // Without a client secret this is 3DSync's own client, refreshed through
    // the site's Worker, which holds its secret (driveRefreshRequest()).
    std::string url;
    std::string body = driveRefreshRequest(_clientId, _clientSecret, _refreshToken, url);
    debugf("token refresh via %s\n", url.c_str());

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/x-www-form-urlencoded");
    _curl.setURL(url);
    _curl.setHeaders(headers);
    _curl.setPostData(body);
    int result = _performWithRetry();
    curl_slist_free_all(headers);

    // Earliest point at which a server clock is available, so clock-skew
    // detection has something to compare against before the first transfer.
    std::string date = _curl.getResponseHeader("Date");
    if (!date.empty())
        _lastServerTime = date;

    if (result != 0)
    {
        printf("Token refresh request failed\n");
        debugf("token refresh returned %d (HTTP %ld)\n", result, _curl.getStatusCode());
        // Google's answer and the Worker's share this shape.
        std::string error = jsonString(_curl.getResponse(), "error");
        if (error == "invalid_grant")
        {
            printf("  The login has expired or was revoked.\n");
            printf("  Log in again with the configurator.\n");
        }
        else if (_clientSecret.empty() && _curl.getStatusCode() == 503)
        {
            printf("  3DSync's Google sign-in is not\n");
            printf("  available right now; try again later.\n");
        }
        return false;
    }

    std::string accessToken = _extractJsonString(_curl.getResponse(), "access_token");
    if (accessToken.empty())
    {
        printf("Failed to parse access_token from refresh response\n");
        debugBody("refresh response", _curl.getResponse());
        return false;
    }

    _token = accessToken;
    printf("Google Drive access token refreshed successfully\n");
    return true;
}

std::string GoogleDrive::_extractJsonString(const std::string &json, const std::string &key)
{
    // Handle both compact ("key":"value") and spaced ("key": "value") JSON
    for (const char *sep : {"\":\"", "\": \""})
    {
        std::string search = "\"" + key + sep;
        size_t pos = json.find(search);
        if (pos != std::string::npos)
        {
            pos += search.size();
            size_t end = json.find('"', pos);
            if (end != std::string::npos)
                return json.substr(pos, end - pos);
        }
    }
    return "";
}

std::string GoogleDrive::_urlEncode(const std::string &value)
{
    std::string result;
    for (unsigned char c : value)
    {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
        {
            result += c;
        }
        else
        {
            char buffer[4];
            snprintf(buffer, sizeof(buffer), "%%%02X", c);
            result += buffer;
        }
    }
    return result;
}

std::string GoogleDrive::_jsonEscape(std::string value)
{
    std::string escaped;
    for (auto character : value)
    {
        switch (character)
        {
        case '"':
        case '\\':
            escaped += '\\';
            escaped += character;
            break;
        case '\b':
            escaped += "\\b";
            break;
        case '\f':
            escaped += "\\f";
            break;
        case '\n':
            escaped += "\\n";
            break;
        case '\r':
            escaped += "\\r";
            break;
        case '\t':
            escaped += "\\t";
            break;
        default:
            if ((unsigned char)character < 0x20)
            {
                char buffer[7];
                snprintf(buffer, sizeof(buffer), "\\u%04x", (unsigned char)character);
                escaped += buffer;
            }
            else
            {
                escaped += character;
            }
            break;
        }
    }
    return escaped;
}

std::string GoogleDrive::_driveFileName(std::string path)
{
    while (path.size() > 0 && path[0] == '/')
    {
        path.erase(0, 1);
    }
    for (auto &character : path)
    {
        if (character == '/')
        {
            character = '_';
        }
    }
    return path;
}

std::string GoogleDrive::_readFile(FILE *file)
{
    std::string contents;
    if (fseek(file, 0, SEEK_END) == 0)
    {
        long size = ftell(file);
        if (size != -1 && size > 0)
        {
            contents.reserve(size);
        }
        if (fseek(file, 0, SEEK_SET) != 0)
        {
            printf("Failed to seek file: %s\n", strerror(errno));
            return contents;
        }
    }

    char buffer[4096];
    size_t read;
    while ((read = fread(buffer, 1, sizeof(buffer), file)) > 0)
    {
        contents.append(buffer, read);
    }
    // A read error here truncates the upload silently: the multipart body is
    // built from whatever arrived and Drive accepts it.
    if (ferror(file))
        debugf("reading the local file failed after %d bytes: %s\n",
               (int)contents.size(), strerror(errno));
    return contents;
}

// ---------------------------------------------------------------------------
// _performWithRetry  — wraps _curl.perform() with up to 3 attempts.
// Classifies errors and sets _fatalError for conditions that will affect every
// subsequent request (401 auth failure, 403 API-disabled / permission denied).
// Returns 0 on success, negative on fatal error, positive HTTP status on
// per-file / transient errors.
// ---------------------------------------------------------------------------
int GoogleDrive::_performWithRetry()
{
    // Fast-fail: a previous call already hit a fatal error.
    if (_fatalError)
        return -1;

    for (int attempt = 0; attempt < 3; attempt++)
    {
        int curlRes = _curl.perform();
        long status = _curl.getStatusCode();
        // Any answer from the server: it is still there (ConnectionFailures).
        // A status counts even with a transport error: a server that sends
        // 413 and closes during a PUT answered.
        if (status != 0 || (!Curl::wasCancelled(curlRes) && !Curl::isConnectionError(curlRes)))
            _connectionFailures.answered();

        if (Curl::wasCancelled(curlRes))
        {
            debugf("  stopped by START: %s\n", _curl.getURL().c_str());
            return curlRes;
        }
        std::string refusedTo;
        if (_curl.redirectRefused(curlRes, refusedTo))
        {
            Curl::printRedirectRefused(displayName(), refusedTo);
            _fatalError = true;
            return curlRes;
        }
        if (curlRes == CURLE_TOO_MANY_REDIRECTS)
        {
            Curl::printTooManyRedirects(displayName());
            _fatalError = true;
            return curlRes;
        }
        if (Curl::isCertificateError(curlRes))
        {
            _curl.printCertificateHelp(displayName().c_str(), curlRes, false);
            _fatalError = true;
            return curlRes;
        }
        // Past the in-memory cap: it would stop there again (curl.cpp says so).
        if (_curl.responseTooLarge())
            return curlRes;
        // Network-level failure (timeout, DNS, TLS, …)
        if (curlRes != 0)
        {
            printf("  Network error (attempt %d/3):\n", attempt + 1);
            printf("    %s\n", curl_easy_strerror((CURLcode)curlRes));
            debugf("  %s\n", _curl.getURL().c_str());
            if (attempt < 2)
            {
                _curl.rewindDownloadFile();   // discard any partial body written to temp file
                svcSleepThread(2000000000LL); // 2 s back-off
                continue;
            }
            if (status == 0)
                _countConnectionFailure(curlRes);
            return curlRes;
        }

        // HTTP success
        if (status >= 200 && status < 300)
            return 0;

        // Extract Drive error message from the response body for display.
        // (getResponse() returns "" when the body was streamed to a file.)
        std::string errMsg = _extractJsonString(_curl.getResponse(), "message");
        printf(CONSOLE_RED "  Drive API error: HTTP %ld" CONSOLE_RESET "\n", status);
        if (!errMsg.empty())
            printf(CONSOLE_RED "  %s" CONSOLE_RESET "\n", printableName(errMsg).c_str());
        debugf("  %s (attempt %d/3)\n", _curl.getURL().c_str(), attempt + 1);
        if (errMsg.empty())
            debugf("  the response carried no \"message\" field\n");

        // Rate-limited — retry after a wait
        if (status == 429 && attempt < 2)
        {
            printf("  Rate limited, waiting 10 seconds...\n");
            _curl.rewindDownloadFile(); // discard error body written to temp file
            svcSleepThread(10000000000LL);
            continue;
        }

        // Fatal: authentication failure
        if (status == 401)
        {
            printf(CONSOLE_RED "  FATAL: Authentication failed." CONSOLE_RESET "\n");
            printf("  Your refresh token may be invalid or revoked.\n");
            printf("  Re-run the configurator to get a new one.\n");
            _fatalError = true;
            return -401;
        }

        // HTTP 403: distinguish retryable quota errors from unrecoverable failures.
        // (getResponse() returns "" for downloads since the body went to the temp
        // file — in that case reason is empty and we treat the 403 as fatal.)
        if (status == 403)
        {
            std::string reason = _extractJsonString(_curl.getResponse(), "reason");

            if ((reason == "rateLimitExceeded" || reason == "userRateLimitExceeded") && attempt < 2)
            {
                printf("  Rate limited (403), waiting 10 seconds...\n");
                _curl.rewindDownloadFile();
                svcSleepThread(10000000000LL);
                continue;
            }

            printf(CONSOLE_RED "  FATAL: Access denied (HTTP 403)." CONSOLE_RESET "\n");
            if (reason.empty())
                debugf("  no reason in the body (a download streams it to the "
                       "temp file), so the 403 is taken as fatal\n");
            if (reason == "accessNotConfigured")
            {
                printf("  The Drive API is not enabled in your\n");
                printf("  Google Cloud project.\n");
                printf("  Visit console.cloud.google.com to enable it.\n");
            }
            else
            {
                printf("  The Drive API may not be enabled, or this\n");
                printf("  account lacks the required permissions.\n");
                printf("  Check the API settings at\n");
                printf("  console.cloud.google.com.\n");
            }
            _fatalError = true;
            return -403;
        }

        // Per-file / transient error
        return (int)status;
    }
    debugf("  giving up on %s after 3 attempts\n", _curl.getURL().c_str());
    return -1; // exhausted retries
}

void GoogleDrive::_countConnectionFailure(int curlRes)
{
    if (!Curl::isConnectionError(curlRes) || !_connectionFailures.gaveUp((long long)time(NULL)))
        return;
    printf(CONSOLE_RED "  FATAL: %s is unreachable." CONSOLE_RESET "\n",
           displayName().c_str());
    debugf("  %d requests in a row failed to reach the server\n",
           _connectionFailures.count());
    _fatalError = true;
}

bool GoogleDrive::hasFatalError() const { return _fatalError; }

// ---------------------------------------------------------------------------
// ensureFolderPath  — resolves or creates each '/'-separated segment of path
// under _folderId, returning the Drive ID of the deepest folder.
// ---------------------------------------------------------------------------
std::string GoogleDrive::ensureFolderPath(const std::string &path)
{
    if (_fatalError)
        return "";

    std::string current = _folderId.empty() ? "root" : _folderId;
    if (path.empty())
        return current;

    size_t start = 0;
    while (start < path.size())
    {
        size_t end = path.find('/', start);
        if (end == std::string::npos)
            end = path.size();
        std::string segment = path.substr(start, end - start);
        if (!segment.empty())
        {
            std::string id = _findOrCreateFolder(segment, current);
            if (id.empty())
                break;
            current = id;
        }
        start = end + 1;
    }
    return current;
}

// ---------------------------------------------------------------------------
// _listFolderContents  — Drive files.list for a single folder, with
// nextPageToken pagination.  Returns all children (files + sub-folders).
// ---------------------------------------------------------------------------
std::vector<DriveFileInfo> GoogleDrive::_listFolderContents(const std::string &folderId)
{
    std::vector<DriveFileInfo> result;
    if (_fatalError)
        return result;
    std::string pageToken;

    do
    {
        std::string query = "'" + folderId + "' in parents and trashed=false";
        std::string url = "https://www.googleapis.com/drive/v3/files"
                          "?fields=nextPageToken,files(id,name,md5Checksum,size,modifiedTime,mimeType)"
                          "&pageSize=1000"
                          "&q=" +
                          _urlEncode(query);
        if (!pageToken.empty())
            url += "&pageToken=" + _urlEncode(pageToken);

        std::string auth = "Authorization: Bearer " + _token;
        struct curl_slist *headers = NULL;
        headers = curl_slist_append(headers, auth.c_str());
        _curl.setURL(url);
        _curl.setHeaders(headers);
        _curl.resetToGet();
        int res = _performWithRetry();
        curl_slist_free_all(headers);

        if (res != 0)
        {
            printf("Drive list failed for folder %s\n", folderId.c_str());
            // A listing with a page or a folder missing must not pass for the
            // whole: its files would look absent on Drive, and be uploaded as
            // same-named duplicates over a version nobody compared.  list()
            // fails, and the engine leaves Drive out of this path.
            debugf("listing folder %s stopped after %d file(s) with %d\n",
                   folderId.c_str(), (int)result.size(), res);
            _listStopped = true;
            break;
        }

        // Capture the Date header from the first page for clock-skew detection
        if (pageToken.empty())
        {
            std::string date = _curl.getResponseHeader("Date");
            if (!date.empty())
                _lastServerTime = date;
        }

        std::string response = _curl.getResponse();
        pageToken = _extractJsonString(response, "nextPageToken");

        // Drive omits "files" for an empty folder.  Split string-aware: a '}'
        // in a file name must not cut its object short, which would drop the
        // md5Checksum and size the download is checked against.
        std::vector<std::string> objects;
        jsonSplitArray(response, "files", objects);
        if (objects.empty())
            debugf("no files listed for folder %s\n", folderId.c_str());
        for (const std::string &obj : objects)
        {
            DriveFileInfo info;
            info.id = _extractJsonString(obj, "id");
            info.name = _extractJsonString(obj, "name");
            info.md5 = _extractJsonString(obj, "md5Checksum");
            info.modifiedTime = _extractJsonString(obj, "modifiedTime");
            info.size = parseListedSize(_extractJsonString(obj, "size"));
            std::string mime = _extractJsonString(obj, "mimeType");
            info.isFolder = (mime == "application/vnd.google-apps.folder");

            if (!info.id.empty() && !info.name.empty())
                result.push_back(info);
        }
    } while (!pageToken.empty());

    return result;
}

// ---------------------------------------------------------------------------
// _listFolderRecursiveImpl  — depth-first traversal; prefix is the relative
// path built so far (starts empty, gains "/<name>" per level).
// ---------------------------------------------------------------------------
void GoogleDrive::_listFolderRecursiveImpl(const std::string &folderId,
                                           const std::string &prefix,
                                           std::map<std::string, DriveFileInfo> &result)
{
    auto items = _listFolderContents(folderId);
    if (_listStopped)
        return; // a page failed: what did arrive is not the folder
    for (auto &item : items)
    {
        std::string rel = prefix + "/" + item.name;
        if (item.isFolder)
        {
            const char *why = _limits.refuse(rel);
            if (why)
            {
                printf("Drive: %s;\n  listing stopped.\n", why);
                _listStopped = true;
                return;
            }
            _listFolderRecursiveImpl(item.id, rel, result);
            if (_listStopped)
                return;
        }
        else
        {
            item.relPath = rel;
            result[rel] = item;
        }
    }
}

std::map<std::string, DriveFileInfo> GoogleDrive::listFolderRecursive(const std::string &folderId)
{
    std::map<std::string, DriveFileInfo> result;
    _listStopped = false;
    _limits = RemoteListLimits();
    _listFolderRecursiveImpl(folderId, "", result);
    return result;
}

// ---------------------------------------------------------------------------
// syncUpload  — upload or update a local file preserving the relative path
// structure on Drive (subfolders are created on the fly).
// Returns the Drive file ID; fills outMd5 from the Drive response.
// ---------------------------------------------------------------------------
std::string GoogleDrive::syncUpload(const std::string &rootFolderId,
                                    const std::string &relPath,
                                    const std::string &localPath,
                                    const std::string &existingId,
                                    std::string &outMd5)
{
    if (_fatalError)
        return "";

    // Resolve the parent Drive folder, creating subfolders as needed
    std::string parentFolderId = rootFolderId;
    std::string fileName;

    // Split relPath (e.g. "/saves/TitleA/001.sav") into dir + filename
    std::string trimmed = relPath;
    while (!trimmed.empty() && trimmed[0] == '/')
        trimmed.erase(0, 1);

    size_t lastSlash = trimmed.rfind('/');
    if (lastSlash != std::string::npos)
    {
        std::string dirPart = trimmed.substr(0, lastSlash);
        fileName = trimmed.substr(lastSlash + 1);

        // Create intermediate folders
        size_t start = 0;
        while (start < dirPart.size())
        {
            size_t end = dirPart.find('/', start);
            if (end == std::string::npos)
                end = dirPart.size();
            std::string seg = dirPart.substr(start, end - start);
            if (!seg.empty())
            {
                std::string id = _findOrCreateFolder(seg, parentFolderId);
                if (id.empty())
                {
                    printf("syncUpload: cannot create folder '%s'\n", seg.c_str());
                    return "";
                }
                parentFolderId = id;
            }
            start = end + 1;
        }
    }
    else
    {
        fileName = trimmed;
    }

    FILE *file = fopen(localPath.c_str(), "rb");
    if (!file)
    {
        printf("syncUpload: cannot open %s: %s\n", localPath.c_str(), strerror(errno));
        return "";
    }
    debugf("uploading %s to folder %s%s\n", relPath.c_str(), parentFolderId.c_str(),
           existingId.empty() ? "" : " (update)");
    std::string fileContents = _readFile(file);
    fclose(file);

    std::string boundary = "3DSyncBoundary" + std::to_string(_uploadCount++);
    while (fileContents.find(boundary) != std::string::npos)
        boundary += "x";

    // Metadata part
    std::string metadata = "{\"name\":\"" + _jsonEscape(fileName) + "\"";
    if (existingId.empty())
        metadata += ",\"parents\":[\"" + _jsonEscape(parentFolderId) + "\"]";
    metadata += "}";

    std::string body;
    body += "--" + boundary + "\r\n";
    body += "Content-Type: application/json; charset=UTF-8\r\n\r\n";
    body += metadata + "\r\n";
    body += "--" + boundary + "\r\n";
    body += "Content-Type: application/octet-stream\r\n\r\n";
    body += fileContents;
    body += "\r\n--" + boundary + "--\r\n";

    std::string auth = "Authorization: Bearer " + _token;
    std::string contentType = "Content-Type: multipart/related; boundary=" + boundary;
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, auth.c_str());
    headers = curl_slist_append(headers, contentType.c_str());
    headers = curl_slist_append(headers, "Expect:");

    std::string url = "https://www.googleapis.com/upload/drive/v3/files";
    if (existingId.empty())
    {
        url += "?uploadType=multipart&fields=id,md5Checksum";
    }
    else
    {
        url += "/" + existingId + "?uploadType=multipart&fields=id,md5Checksum";
    }

    _curl.setURL(url);
    _curl.setHeaders(headers);
    _curl.setPostData(body);
    if (!existingId.empty())
        _curl.setPatch();
    int res = _performWithRetry();
    if (!existingId.empty())
        _curl.clearCustomRequest();
    curl_slist_free_all(headers);

    if (res != 0)
    {
        // If a PATCH failed because the Drive file no longer exists (e.g. the
        // user deleted it on Drive), fall back to creating a new file.
        if (!existingId.empty() && _curl.getStatusCode() == 404)
        {
            printf("  Drive file %s gone, retrying as new upload\n", existingId.c_str());
            url = "https://www.googleapis.com/upload/drive/v3/files"
                  "?uploadType=multipart&fields=id,md5Checksum";
            // Re-add parents to metadata now that we're creating a new file
            std::string newMetadata = "{\"name\":\"" + _jsonEscape(fileName) +
                                      "\",\"parents\":[\"" + _jsonEscape(parentFolderId) + "\"]}";
            std::string newBody;
            newBody += "--" + boundary + "\r\n";
            newBody += "Content-Type: application/json; charset=UTF-8\r\n\r\n";
            newBody += newMetadata + "\r\n";
            newBody += "--" + boundary + "\r\n";
            newBody += "Content-Type: application/octet-stream\r\n\r\n";
            newBody += fileContents;
            newBody += "\r\n--" + boundary + "--\r\n";

            struct curl_slist *retryHeaders = NULL;
            retryHeaders = curl_slist_append(retryHeaders, auth.c_str());
            retryHeaders = curl_slist_append(retryHeaders, contentType.c_str());
            retryHeaders = curl_slist_append(retryHeaders, "Expect:");
            _curl.setURL(url);
            _curl.setHeaders(retryHeaders);
            _curl.setPostData(newBody);
            res = _performWithRetry();
            curl_slist_free_all(retryHeaders);
        }

        if (res != 0)
        {
            printf("syncUpload failed for %s\n", localPath.c_str());
            debugf("  HTTP %ld for %s\n", _curl.getStatusCode(), relPath.c_str());
            return "";
        }
    }

    std::string response = _curl.getResponse();
    std::string fileId = _extractJsonString(response, "id");
    outMd5 = _extractJsonString(response, "md5Checksum");
    // Without an md5 the manifest records no tag, and the next run sees the
    // remote side as changed.
    if (outMd5.empty())
    {
        debugf("no md5Checksum in the upload response for %s\n", relPath.c_str());
        debugBody("  upload response", response);
    }

    // If Drive omitted md5Checksum (shouldn't happen for binary files), fall back to ""
    return fileId;
}

// ---------------------------------------------------------------------------
// downloadFile  — stream Drive file content to a temp file then atomically
// rename to localPath to avoid partial writes on failure.
// ---------------------------------------------------------------------------
bool GoogleDrive::downloadFile(const DriveFileInfo &file, const std::string &localPath)
{
    if (_fatalError)
        return false;

    std::string tmpPath;
    FILE *fp = openTempFor(localPath, tmpPath);
    if (!fp)
        return false;

    std::string url = "https://www.googleapis.com/drive/v3/files/" + file.id + "?alt=media";
    std::string auth = "Authorization: Bearer " + _token;
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, auth.c_str());

    _curl.setURL(url);
    _curl.setHeaders(headers);
    _curl.setDownloadFile(fp);
    _curl.resetToGet();
    int res = _performWithRetry();
    _curl.clearDownloadFile();
    curl_slist_free_all(headers);

    if (res != 0)
    {
        fclose(fp);
        if (!Curl::wasCancelled(res)) // START: the engine says so
            printf("downloadFile failed for %s\n", localPath.c_str());
        debugf("download of Drive id %s returned %d (HTTP %ld)\n", file.id.c_str(),
               res, _curl.getStatusCode());
        // The API error went into the temp file, which is deleted next.
        debugFileBody("  error body", tmpPath);
        remove(tmpPath.c_str());
        return false;
    }

    DownloadCheck check;
    check.received = _curl.downloadedBytes();
    check.hashOf = computeMd5Hex;
    check.expectedHash = file.md5;
    // Without an md5Checksum the size is all there is to check against.
    check.expectedSize = file.size;
    return finishDownload(fp, tmpPath, localPath, check);
}

std::string GoogleDrive::getServerTime() const
{
    return _lastServerTime;
}

// ---------------------------------------------------------------------------
// SyncProvider implementation
// ---------------------------------------------------------------------------
// Thin adapters over the Drive-native methods above.  The engine only ever
// sees RemoteFileInfo; Drive file IDs travel in its id field.
// ---------------------------------------------------------------------------

std::string GoogleDrive::ensureRoot(const std::string &remoteName)
{
    // Folder.<name>= keys are lowercased; remoteName is spelled as written.
    auto chosen = _pathFolders.find(asciiLower(remoteName));
    if (chosen != _pathFolders.end())
        return _checkChosenFolder(remoteName, chosen->second);
    return ensureFolderPath(remoteName);
}

std::string GoogleDrive::_checkChosenFolder(const std::string &remoteName,
                                            const std::string &folderId)
{
    if (_fatalError)
        return "";
    std::string auth = "Authorization: Bearer " + _token;
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, auth.c_str());
    _curl.setURL("https://www.googleapis.com/drive/v3/files/" + _urlEncode(folderId) +
                 "?fields=id,mimeType,trashed&supportsAllDrives=true");
    _curl.setHeaders(headers);
    _curl.resetToGet();
    int result = _performWithRetry();
    curl_slist_free_all(headers);

    const std::string &body = _curl.getResponse();
    bool folder = result == 0 && _extractJsonString(body, "mimeType") == "application/vnd.google-apps.folder";
    if (folder && !jsonTrue(body, "trashed"))
    {
        debugf("%s: chosen Drive folder %s\n", remoteName.c_str(), folderId.c_str());
        return folderId;
    }
    if (_fatalError)
        return "";
    // A 404 is also what a folder no longer shared with 3DSync's client
    // looks like: drive.file sees only what was picked.
    debugf("%s: chosen folder %s unusable (%d, folder=%d)\n", remoteName.c_str(),
           folderId.c_str(), result, folder ? 1 : 0);
    printf(CONSOLE_RED "  The Drive folder chosen for this path\n"
           "  is gone, in the trash, or no longer\n"
           "  shared with 3DSync." CONSOLE_RESET "\n");
    printf("  Choose it again in the configurator.\n");
    return "";
}

bool GoogleDrive::list(const std::string &root, const ExtensionFilter &filter,
                       std::map<std::string, RemoteFileInfo> &out)
{
    (void)filter; // every file costs the same here, filtered or not
    std::map<std::string, DriveFileInfo> driveFiles = listFolderRecursive(root);
    if (_fatalError || _listStopped)
        return false;

    for (auto &kv : driveFiles)
    {
        RemoteFileInfo info;
        info.id = kv.second.id;
        info.relPath = kv.first;
        info.tag = kv.second.md5;
        info.size = kv.second.size;
        out[kv.first] = info;
    }
    return true;
}

bool GoogleDrive::download(const RemoteFileInfo &file, const std::string &localPath)
{
    DriveFileInfo dfi = {};
    dfi.id = file.id;
    dfi.relPath = file.relPath;
    dfi.md5 = file.tag;
    dfi.size = file.size;
    return downloadFile(dfi, localPath);
}

bool GoogleDrive::upload(const std::string &root, const std::string &relPath,
                         const std::string &localPath, const RemoteFileInfo *existing,
                         std::string &outTag, std::string &outId)
{
    std::string existingId = existing ? existing->id : std::string();
    std::string md5;
    std::string fileId = syncUpload(root, relPath, localPath, existingId, md5);
    if (fileId.empty())
        return false;

    outTag = md5;
    outId = fileId;
    return true;
}

std::string GoogleDrive::localTag(const std::string &localPath)
{
    return computeMd5Hex(localPath);
}

// The flat upload knows only FolderId=; a folder chosen for this entry is
// the n-way sync's to upload into.
bool GoogleDrive::hasLegacyUpload(const std::string &remoteName) const
{
    return _pathFolders.count(asciiLower(remoteName)) == 0;
}

bool GoogleDrive::legacyUpload(const std::string &localBase,
                               const std::string &remoteName,
                               const std::vector<std::string> &files, SyncUi &ui)
{
    if (!hasLegacyUpload(remoteName))
    {
        debugf("%s has a chosen Drive folder: no legacy upload\n", remoteName.c_str());
        return false;
    }
    std::map<std::pair<std::string, std::string>, std::vector<std::string>> paths;
    paths[std::make_pair(localBase, remoteName)] = files;
    // The return value says only whether the run was cancelled or hit a fatal
    // error, both of which the caller re-checks through hasFatalError(); a
    // per-file failure never reaches it at all.
    if (!upload(paths, ui))
        debugf("legacy upload of %s stopped early\n", remoteName.c_str());
    return true;
}
