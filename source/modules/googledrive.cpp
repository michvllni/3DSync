#include "googledrive.h"

#include "../utils/cancel.h"
#include "../utils/debug.h"
#include "../utils/fsutil.h"
#include "../utils/hash.h"
#include "../utils/json.h"
#include "../utils/pathutil.h"
#include "remoteparse.h"
#include "../sync/syncengine.h"
#include <3ds.h>
#include <set>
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
    _curl.setBearerToken(_token);
    return !_token.empty();
}

std::string GoogleDrive::_findOrCreateFolder(const std::string &name, const std::string &parentId)
{
    if (_fatalError)
        return "";

    std::string cacheKey = parentId + "/" + name;
    auto it = _folderCache.find(cacheKey);
    if (it != _folderCache.end())
        return it->second;

    // Drive's query language quotes with ' and escapes with a backslash.
    std::string safeName;
    for (char c : name)
    {
        if (c == '\\' || c == '\'')
            safeName += '\\';
        safeName += c;
    }
    std::string query = "name='" + safeName + "'"
                        " and mimeType='application/vnd.google-apps.folder'"
                        " and '" + parentId + "' in parents and trashed=false";
    std::string searchUrl = "https://www.googleapis.com/drive/v3/files"
                            "?fields=files(id)&q=" + _urlEncode(query);

    // Search, create only after a search that worked and found nothing, and
    // search again when the create broke off: it may have been made all the
    // same, and creating twice would leave two folders of the same name.  A
    // failure is never cached and never falls back to the parent: that
    // synced the folder above, up to all of My Drive (#60 B6).
    for (int round = 0; round < 2; round++)
    {
        _curl.setURL(searchUrl);
        _curl.setHeaders(NULL);
        _curl.resetToGet();
        if (_performWithRetry() != 0)
        {
            if (!_fatalError && !transferCancelled())
                printf("Drive: cannot look up the folder\n  %s\n", printableName(name).c_str());
            return "";
        }
        std::vector<std::string> found;
        jsonSplitArray(_curl.getResponse(), "files", found);
        if (!found.empty())
        {
            if (found.size() > 1)
                debugf("%d Drive folders named '%s' in %s; using the first\n",
                       (int)found.size(), name.c_str(), parentId.c_str());
            std::string folderId = jsonString(found[0], "id");
            if (folderId.empty())
                return "";
            _folderCache[cacheKey] = folderId;
            return folderId;
        }
        if (round == 1)
            break; // created, it said, yet not there

        printf("Creating Drive folder: %s\n", printableName(name).c_str());
        std::string body = "{\"name\":\"" + jsonEscape(name) + "\""
                           ",\"mimeType\":\"application/vnd.google-apps.folder\""
                           ",\"parents\":[\"" + jsonEscape(parentId) + "\"]}";
        struct curl_slist *headers = curl_slist_append(NULL, "Content-Type: application/json");
        _curl.setURL("https://www.googleapis.com/drive/v3/files?fields=id");
        _curl.setHeaders(headers);
        _curl.setPostData(body);
        int result = _performOn(_curl, DRIVE_REQ_AUTH | DRIVE_REQ_ONCE);
        curl_slist_free_all(headers);
        if (result == 0)
        {
            std::string folderId = jsonString(_curl.getResponse(), "id");
            if (!folderId.empty())
            {
                _folderCache[cacheKey] = folderId;
                return folderId;
            }
            debugBody("create folder response", _curl.getResponse());
        }
        if (_fatalError || transferCancelled())
            return "";
        debugf("creating folder '%s' returned %d; looking again\n", name.c_str(), result);
        svcSleepThread(2000000000LL);
    }
    printf("Drive: cannot create the folder\n  %s\n", printableName(name).c_str());
    return "";
}

bool GoogleDrive::_refreshAccessToken()
{
    printf("Refreshing Google Drive access token...\n");
    // Without a client secret this is 3DSync's own client, refreshed through
    // the site's Worker, which holds its secret (driveRefreshRequest()).
    std::string url;
    std::string body = driveRefreshRequest(_clientId, _clientSecret, _refreshToken, url);
    debugf("token refresh via %s\n", url.c_str());

    // Its own handle, which never carries the access token: a refresh in the
    // middle of a request leaves that request's state on _curl untouched.
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/x-www-form-urlencoded");
    _tokenCurl.setURL(url);
    _tokenCurl.setHeaders(headers);
    _tokenCurl.setPostData(body);
    int result = _performOn(_tokenCurl, 0);
    curl_slist_free_all(headers);

    // Earliest point at which a server clock is available, so clock-skew
    // detection has something to compare against before the first transfer.
    std::string date = _tokenCurl.getResponseHeader("Date");
    if (!date.empty())
        _lastServerTime = date;

    if (result != 0)
    {
        printf("Token refresh request failed\n");
        debugf("token refresh returned %d (HTTP %ld)\n", result, _tokenCurl.getStatusCode());
        // Google's answer and the Worker's share this shape.
        std::string error = jsonString(_tokenCurl.getResponse(), "error");
        if (error == "invalid_grant")
        {
            printf("  The login has expired or was revoked.\n");
            printf("  Log in again with the configurator.\n");
        }
        else if (_clientSecret.empty() && _tokenCurl.getStatusCode() == 503)
        {
            printf("  3DSync's Google sign-in is not\n");
            printf("  available right now; try again later.\n");
        }
        return false;
    }

    std::string accessToken = jsonString(_tokenCurl.getResponse(), "access_token");
    if (accessToken.empty())
    {
        printf("Failed to parse access_token from refresh response\n");
        debugBody("refresh response", _tokenCurl.getResponse());
        return false;
    }

    _token = accessToken;
    _curl.setBearerToken(_token);
    _lastRefreshMs = osGetTime();
    printf("Google Drive access token refreshed successfully\n");
    return true;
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
// _performOn  — see the header.  Sets _fatalError for conditions that will
// affect every later request: a 401 a refresh did not cure, a 403 for the
// whole account, a certificate or redirect refused, a server gone.
// ---------------------------------------------------------------------------
int GoogleDrive::_performOn(Curl &c, int flags)
{
    // Fast-fail: a previous call already hit a fatal error.
    if (_fatalError)
        return -1;

    bool once = (flags & DRIVE_REQ_ONCE) != 0;
    bool refreshed = false;
    for (int attempt = 0; attempt < 3; attempt++)
    {
        int curlRes = c.perform();
        long status = c.getStatusCode();
        // Any answer from the server: it is still there (ConnectionFailures).
        // A status counts even with a transport error: a server that sends
        // 413 and closes during a PUT answered.
        if (status != 0 || (!Curl::wasCancelled(curlRes) && !Curl::isConnectionError(curlRes)))
            _connectionFailures.answered();

        if (Curl::wasCancelled(curlRes))
        {
            debugf("  stopped by START: %s\n", c.getURL().c_str());
            return curlRes;
        }
        std::string refusedTo;
        if (c.redirectRefused(curlRes, refusedTo))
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
            c.printCertificateHelp(displayName().c_str(), curlRes, false);
            _fatalError = true;
            return curlRes;
        }
        // Past the in-memory cap: it would stop there again (curl.cpp says so).
        if (c.responseTooLarge())
            return curlRes;
        // Network-level failure (timeout, DNS, TLS, …)
        if (curlRes != 0)
        {
            printf("  Network error (attempt %d/3):\n", attempt + 1);
            printf("    %s\n", curl_easy_strerror((CURLcode)curlRes));
            debugf("  %s\n", c.getURL().c_str());
            if (attempt < 2 && !once)
            {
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

        // The error body: in the response, or, for a download, in its file
        // (a 403's reason said nothing before, and every 403 was fatal).
        std::string body = c.getResponse();
        if (body.empty())
            body = c.downloadedBody(16 * 1024);
        std::string reason = driveErrorReason(body);
        std::string errMsg = jsonString(body, "message");
        bool canRefresh = (flags & DRIVE_REQ_AUTH) && !refreshed && !_refreshToken.empty() &&
                          (_lastRefreshMs == 0 || osGetTime() - _lastRefreshMs > 60000);
        DriveErrorAction action = driveErrorAction(status, reason, attempt < 2 && !once, canRefresh);

        // An access token that ran out an hour into the run is not an error.
        if (action != DRIVE_REFRESH)
        {
            printf(CONSOLE_RED "  Drive API error: HTTP %ld" CONSOLE_RESET "\n", status);
            if (!errMsg.empty())
                printf(CONSOLE_RED "  %s" CONSOLE_RESET "\n", printableName(errMsg).c_str());
        }
        debugf("  %s (attempt %d/3, reason \"%s\")\n", c.getURL().c_str(), attempt + 1,
               reason.c_str());

        switch (action)
        {
        case DRIVE_RETRY_RATE:
            printf("  Rate limited, waiting 10 seconds...\n");
            svcSleepThread(10000000000LL);
            continue;
        case DRIVE_RETRY_SERVER:
            printf("  Drive busy, waiting 5 seconds...\n");
            svcSleepThread(5000000000LL);
            continue;
        case DRIVE_REFRESH:
            // Access tokens last an hour; the one from connect() runs out on a
            // long run.  Once per request, and not counted as an attempt.
            debugf("  access token refused (HTTP 401): refreshing it\n");
            refreshed = true;
            if (!_refreshAccessToken())
            {
                // A refused refresh has said so itself.
                if (!_fatalError)
                    printf(CONSOLE_RED "  FATAL: the Drive login could not be renewed." CONSOLE_RESET "\n");
                _fatalError = true;
                return -401;
            }
            attempt--;
            continue;
        case DRIVE_FATAL_AUTH:
            printf(CONSOLE_RED "  FATAL: Authentication failed." CONSOLE_RESET "\n");
            printf("  Your refresh token may be invalid or revoked.\n");
            printf("  Re-run the configurator to get a new one.\n");
            _fatalError = true;
            return -401;
        case DRIVE_FATAL_ACCESS:
            printf(CONSOLE_RED "  FATAL: Access denied (HTTP 403)." CONSOLE_RESET "\n");
            if (reason == "storageQuotaExceeded")
            {
                printf("  Google Drive is full. Free some\n");
                printf("  space, then sync again.\n");
            }
            else if (reason == "dailyLimitExceeded" || reason == "quotaExceeded")
            {
                printf("  The Drive API's daily limit is used\n");
                printf("  up; sync again tomorrow.\n");
            }
            else if (reason == "domainPolicy")
            {
                printf("  Your organisation does not allow\n");
                printf("  this app to use its Google Drive.\n");
            }
            else if (reason == "accessNotConfigured")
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
        case DRIVE_THIS_FILE:
        default:
            return (int)status;
        }
    }
    debugf("  giving up on %s after 3 attempts\n", c.getURL().c_str());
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
// under _folderId, returning the Drive ID of the deepest folder, or "" when
// any of them could not be found or created.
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
            // Never the level reached so far: that would sync the parent.
            std::string id = _findOrCreateFolder(segment, current);
            if (id.empty())
                return "";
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
                          "&pageSize=1000&orderBy=createdTime"
                          "&q=" +
                          _urlEncode(query);
        if (!pageToken.empty())
            url += "&pageToken=" + _urlEncode(pageToken);

        _curl.setURL(url);
        _curl.setHeaders(NULL);
        _curl.resetToGet();
        int res = _performWithRetry();

        if (res != 0)
        {
            if (!_fatalError && !transferCancelled())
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
        pageToken = jsonString(response, "nextPageToken");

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
            info.id = jsonString(obj, "id");
            info.name = jsonString(obj, "name");
            info.md5 = jsonString(obj, "md5Checksum");
            info.modifiedTime = jsonString(obj, "modifiedTime");
            info.size = parseListedSize(jsonString(obj, "size"));
            std::string mime = jsonString(obj, "mimeType");
            info.isFolder = (mime == "application/vnd.google-apps.folder");
            // A Google Doc, Sheet or shortcut has no bytes to sync: listed, it
            // looked changed every run and its download stopped Drive (#60 S7).
            if (driveIsGoogleNative(mime))
            {
                debugf("left out: %s (%s)\n", printableName(info.name).c_str(), mime.c_str());
                continue;
            }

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
                    return ""; // _findOrCreateFolder() said why
                parentFolderId = id;
            }
            start = end + 1;
        }
    }
    else
    {
        fileName = trimmed;
    }

    struct stat st;
    if (stat(localPath.c_str(), &st) != 0)
    {
        printf("syncUpload: cannot open %s: %s\n", localPath.c_str(), strerror(errno));
        return "";
    }
    long long size = (long long)st.st_size;
    debugf("uploading %s (%lld bytes) to folder %s%s\n", relPath.c_str(), size,
           parentFolderId.c_str(), existingId.empty() ? "" : " (update)");

    std::string response;
    int res;
    if (!existingId.empty() && size <= DRIVE_MULTIPART_MAX)
        res = _multipartUpdate(existingId, fileName, localPath, response);
    else
        res = _resumableUpload(existingId, fileName, parentFolderId, localPath, size, response);

    // The Drive copy was deleted since the last run: create it again.
    if (res == 404 && !existingId.empty() && !_fatalError)
    {
        printf("  Drive file %s gone, uploading it as new\n", existingId.c_str());
        res = _resumableUpload("", fileName, parentFolderId, localPath, size, response);
    }

    if (res != 0)
    {
        if (!_fatalError && !transferCancelled())
            printf("syncUpload failed for %s\n", localPath.c_str());
        debugf("  %d (HTTP %ld) for %s\n", res, _curl.getStatusCode(), relPath.c_str());
        return "";
    }

    std::string fileId = jsonString(response, "id");
    outMd5 = jsonString(response, "md5Checksum");
    // Without an md5 the manifest records no tag, and the next run sees the
    // remote side as changed.
    if (outMd5.empty())
    {
        debugf("no md5Checksum in the upload response for %s\n", relPath.c_str());
        debugBody("  upload response", response);
    }
    return fileId;
}

int GoogleDrive::_multipartUpdate(const std::string &existingId, const std::string &fileName,
                                  const std::string &localPath, std::string &response)
{
    FILE *file = fopen(localPath.c_str(), "rb");
    if (!file)
    {
        printf("syncUpload: cannot open %s: %s\n", localPath.c_str(), strerror(errno));
        return -1;
    }
    std::string fileContents = _readFile(file);
    bool readFailed = ferror(file) != 0;
    fclose(file);
    if (readFailed)
    {
        // Sent anyway, Drive would keep a truncated save.
        printf("syncUpload: cannot read %s\n", localPath.c_str());
        return -1;
    }

    std::string boundary = "3DSyncBoundary" + std::to_string(_uploadCount++);
    while (fileContents.find(boundary) != std::string::npos)
        boundary += "x";

    std::string body;
    body += "--" + boundary + "\r\n";
    body += "Content-Type: application/json; charset=UTF-8\r\n\r\n";
    body += "{\"name\":\"" + jsonEscape(fileName) + "\"}\r\n";
    body += "--" + boundary + "\r\n";
    body += "Content-Type: application/octet-stream\r\n\r\n";
    body += fileContents;
    body += "\r\n--" + boundary + "--\r\n";
    fileContents.clear();
    fileContents.shrink_to_fit();

    std::string contentType = "Content-Type: multipart/related; boundary=" + boundary;
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, contentType.c_str());
    headers = curl_slist_append(headers, "Expect:");

    // A PATCH of the same bytes twice is the same file: safe to retry.
    _curl.setURL("https://www.googleapis.com/upload/drive/v3/files/" + _urlEncode(existingId) +
                 "?uploadType=multipart&fields=id,md5Checksum");
    _curl.setHeaders(headers);
    _curl.setPostData(body);
    _curl.setPatch();
    int res = _performWithRetry();
    _curl.clearCustomRequest();
    curl_slist_free_all(headers);
    if (res == 0)
        response = _curl.getResponse();
    return res;
}

int GoogleDrive::_resumableUpload(const std::string &existingId, const std::string &fileName,
                                  const std::string &parentId, const std::string &localPath,
                                  long long size, std::string &response)
{
    // A session creates (or changes) the file only once every byte is in,
    // so one that breaks off leaves nothing behind, and one whose last answer
    // was lost is asked about rather than sent again (#60 S11).
    for (int session = 0; session < 3; session++)
    {
        std::string metadata = "{\"name\":\"" + jsonEscape(fileName) + "\"";
        if (existingId.empty())
            metadata += ",\"parents\":[\"" + jsonEscape(parentId) + "\"]";
        metadata += "}";
        std::string url = "https://www.googleapis.com/upload/drive/v3/files";
        if (!existingId.empty())
            url += "/" + _urlEncode(existingId);
        url += "?uploadType=resumable&fields=id,md5Checksum";

        std::string length = "X-Upload-Content-Length: " + std::to_string(size);
        struct curl_slist *headers = NULL;
        headers = curl_slist_append(headers, "Content-Type: application/json; charset=UTF-8");
        headers = curl_slist_append(headers, "X-Upload-Content-Type: application/octet-stream");
        headers = curl_slist_append(headers, length.c_str());
        _curl.setURL(url);
        _curl.setHeaders(headers);
        _curl.setPostData(metadata);
        if (!existingId.empty())
            _curl.setPatch();
        int res = _performWithRetry();
        _curl.clearCustomRequest();
        curl_slist_free_all(headers);
        if (res != 0)
            return res; // a 404 for a file gone since: the caller creates it
        std::string sessionUrl = _curl.getResponseHeader("Location");
        // The save goes wherever this points, without the token but whole:
        // only ever to Drive's own upload endpoint.
        static const char DRIVE_UPLOAD_PREFIX[] = "https://www.googleapis.com/upload/drive/v3/files";
        if (sessionUrl.compare(0, sizeof(DRIVE_UPLOAD_PREFIX) - 1, DRIVE_UPLOAD_PREFIX) != 0 ||
            (sessionUrl.size() > sizeof(DRIVE_UPLOAD_PREFIX) - 1 &&
             strchr("/?", sessionUrl[sizeof(DRIVE_UPLOAD_PREFIX) - 1]) == NULL))
        {
            printf("Drive: no upload session in the answer\n");
            debugf("  Location: \"%s\"\n", sessionUrl.c_str());
            return -1;
        }

        FILE *fp = fopen(localPath.c_str(), "rb");
        if (!fp)
        {
            printf("syncUpload: cannot open %s: %s\n", localPath.c_str(), strerror(errno));
            return -1;
        }
        headers = NULL;
        headers = curl_slist_append(headers, "Content-Type: application/octet-stream");
        headers = curl_slist_append(headers, "Expect:");
        // The session URL is the authorisation: no access token, which could
        // run out during a long upload, and a 401 here could not be answered
        // by sending the streamed body again.
        _curl.setBearerToken("");
        _curl.setURL(sessionUrl);
        _curl.setHeaders(headers);
        _curl.setReadData(fp, (curl_off_t)size);
        _curl.setCustomRequest("PUT");
        res = _performOn(_curl, DRIVE_REQ_ONCE);
        _curl.clearCustomRequest();
        _curl.resetToGet();
        _curl.setBearerToken(_token);
        curl_slist_free_all(headers);
        fclose(fp);

        if (res == 0)
        {
            response = _curl.getResponse();
            return 0;
        }
        long status = _curl.getStatusCode();
        if (Curl::wasCancelled(res) || _fatalError)
            return res;
        // Broken off, or the server failed: did the bytes arrive anyway?
        // Only a 308 says they did not; a new session after anything else
        // could make the file twice, so then this upload fails instead, and
        // the next run's listing shows whether it got there.
        if (status == 0 || status >= 500 || status == 429)
        {
            int q = -1;
            for (int ask = 0; ask < 3; ask++)
            {
                svcSleepThread(2000000000LL << ask); // 2, 4, 8 s
                q = _querySession(sessionUrl, size, response);
                if (q == 0)
                {
                    debugf("upload session complete after all\n");
                    return 0;
                }
                if (q == 308 || _fatalError || transferCancelled())
                    break;
            }
            if (q != 308)
            {
                debugf("upload session state unknown (%d); not starting another\n", q);
                return -1;
            }
            debugf("upload session incomplete after %d (HTTP %ld); a new one\n", res, status);
            continue;
        }
        // A 404 here is the session, not the file: "gone" to the caller would
        // create a second copy beside the file being updated.
        return status == 404 ? -1 : res;
    }
    debugf("giving up on %s after 3 upload sessions\n", printableName(fileName).c_str());
    return -1;
}

int GoogleDrive::_querySession(const std::string &sessionUrl, long long size,
                               std::string &response)
{
    // An empty PUT that names the total: 200/201 with the file when it is
    // complete, 308 with the range received so far when it is not.
    std::string range = "Content-Range: bytes */" + std::to_string(size);
    struct curl_slist *headers = curl_slist_append(NULL, range.c_str());
    headers = curl_slist_append(headers, "Content-Type:"); // not a form
    _curl.setBearerToken(""); // as for the upload itself
    _curl.setURL(sessionUrl);
    _curl.setHeaders(headers);
    _curl.setPostData("");
    _curl.setCustomRequest("PUT");
    int res = _curl.perform();
    long status = _curl.getStatusCode();
    _curl.clearCustomRequest();
    _curl.resetToGet();
    _curl.setBearerToken(_token);
    curl_slist_free_all(headers);
    debugf("upload session status: curl %d, HTTP %ld\n", res, status);
    if (res == 0 && (status == 200 || status == 201))
    {
        response = _curl.getResponse();
        return 0;
    }
    return res != 0 ? res : (int)status;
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

    std::string url = "https://www.googleapis.com/drive/v3/files/" + _urlEncode(file.id) +
                      "?alt=media";
    _curl.setURL(url);
    _curl.setHeaders(NULL);
    _curl.setDownloadFile(fp);
    _curl.resetToGet();
    int res = _performWithRetry();
    _curl.clearDownloadFile();

    if (res != 0)
    {
        fclose(fp);
        if (!Curl::wasCancelled(res) && !_fatalError) // START: the engine says so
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
    _curl.setURL("https://www.googleapis.com/drive/v3/files/" + _urlEncode(folderId) +
                 "?fields=id,mimeType,trashed&supportsAllDrives=true");
    _curl.setHeaders(NULL);
    _curl.resetToGet();
    int result = _performWithRetry();

    std::string body = _curl.getResponse();
    bool folder = result == 0 && jsonString(body, "mimeType") == "application/vnd.google-apps.folder";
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
                               const std::vector<std::string> &files, SyncUi &ui,
                               SyncSummary &summary, const std::string &label)
{
    if (!hasLegacyUpload(remoteName))
    {
        debugf("%s has a chosen Drive folder: no legacy upload\n", remoteName.c_str());
        return false;
    }
    // Taken over either way: the n-way sync would lay the files out differently.
    if (_fatalError)
        return true;

    std::string folderId = ensureFolderPath(remoteName);
    if (folderId.empty())
    {
        if (!_fatalError && !ui.cancelRequested())
            summary.problems.push_back(label + ":" + remoteName + " (folder not found or created)");
        return true;
    }

    // One listing of the folder: a file of the same name is updated, one
    // with the same checksum left alone.  Before, every run created another
    // copy of every file beside the last (#60 N9).
    _listStopped = false;
    std::vector<DriveFileInfo> listed = _listFolderContents(folderId);
    if (_listStopped || _fatalError)
    {
        if (!_fatalError && !ui.cancelRequested())
            summary.problems.push_back(label + ":" + remoteName + " (not listed)");
        return true;
    }
    // Oldest first (orderBy=createdTime): of the copies earlier versions
    // left, the original is the one updated.  Any copy already holding the
    // file's checksum makes it unchanged.
    std::map<std::string, DriveFileInfo> byName;
    std::map<std::string, std::set<std::string>> md5sByName;
    for (auto &f : listed)
    {
        if (f.isFolder)
            continue;
        if (!byName.count(f.name))
            byName[f.name] = f;
        if (!f.md5.empty())
            md5sByName[f.name].insert(f.md5);
    }

    for (auto &path : files)
    {
        // Asked of the UI rather than read from the buttons here: the sync
        // runs on a worker thread, and only the UI thread may scan input.
        if (ui.cancelRequested())
            return true;

        std::string localPath = localBase + path;
        std::string fileName = _driveFileName(path);
        auto found = byName.find(fileName);
        if (found != byName.end() && md5sByName.count(fileName) &&
            md5sByName[fileName].count(computeMd5Hex(localPath)))
        {
            summary.checkedPaths.insert(localPath);
            continue;
        }

        std::string md5;
        std::string id = syncUpload(folderId, "/" + fileName, localPath,
                                    found != byName.end() ? found->second.id : std::string(), md5);
        if (id.empty())
        {
            if (!ui.cancelRequested())
                summary.failures.push_back({localPath, "upload", label});
            if (_fatalError)
                return true;
            continue;
        }
        summary.uploaded++;
        summary.changes.push_back({localPath, "uploaded", label});
    }
    return true;
}
