#include "webdavremote.h"

#include <stdio.h>
#include <time.h>
#include <string.h>
#include <sys/stat.h>

#include <3ds.h>

#include "../utils/debug.h"
#include "../utils/fsutil.h"
#include "../utils/pathutil.h"
#include "../utils/urlutil.h"
#include "../utils/xmlutil.h"
#include "remoteparse.h"

static const char *PROPFIND_BODY =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
    "<d:propfind xmlns:d=\"DAV:\"><d:prop>"
    "<d:resourcetype/><d:getetag/><d:getcontentlength/><d:getlastmodified/>"
    "</d:prop></d:propfind>";

WebDavRemote::WebDavRemote(const std::string &baseUrl, const std::string &user,
                           const std::string &password, const TlsTrust &trust)
    : _baseUrl(baseUrl), _user(user), _password(password), _fatalError(false),
      _noInfiniteDepth(false), _connecting(false), _authMethods(CURLAUTH_ANY)
{
    _curl.setTrust(trust);
    if (_baseUrl.empty() || _baseUrl[_baseUrl.size() - 1] != '/')
        _baseUrl += '/';

    // Remember the path part so hrefs, which are usually server-relative, can
    // be turned back into paths relative to the sync root.
    size_t schemeEnd = _baseUrl.find("://");
    size_t hostStart = (schemeEnd == std::string::npos) ? 0 : schemeEnd + 3;
    size_t pathStart = _baseUrl.find('/', hostStart);
    // Decoded: hrefs are compared after urlDecode(), so a Url= with %20 or
    // %40 in it would otherwise match nothing and every listing look empty.
    _basePath = urlDecode((pathStart == std::string::npos) ? "/" : _baseUrl.substr(pathStart));
}

bool WebDavRemote::hasFatalError() const { return _fatalError; }

std::string WebDavRemote::_urlFor(const std::string &path) const
{
    // _baseUrl already ends with '/', so the path must not start with one.
    return _baseUrl + urlEncodePath(normalizeRemotePath(path));
}

void WebDavRemote::_prepare()
{
    _curl.reset();
    if (!_user.empty())
        _curl.setUserPassword(_user, _password, _authMethods);
}

void WebDavRemote::_learnAuthMethods()
{
    if (_user.empty() || _authMethods != (long)CURLAUTH_ANY)
        return;
    // CURLAUTH_ANY probes every request without credentials, and _prepare()
    // resets the handle, so libcurl never remembers the answer: every request
    // went out twice, a PUT with its whole body.  Only plain Basic is taken
    // as settled.  Picking it while the server also offers Digest would send
    // the password in the clear where it was never asked for.
    long offered = _curl.getAuthOffered();
    if (offered == CURLAUTH_BASIC)
    {
        debugf("WebDAV: server takes Basic only, sending it unasked from now on\n");
        _authMethods = CURLAUTH_BASIC;
    }
    else if (offered != 0)
        debugf("WebDAV: server offers auth methods 0x%lx, keeps the challenge\n",
               offered);
}

int WebDavRemote::_performWithRetry(FILE *uploadFile, long expectedStatus)
{
    if (_fatalError)
        return -1;

    for (int attempt = 0; attempt < 3; attempt++)
    {
        if (attempt > 0 && uploadFile != NULL)
            rewind(uploadFile);

        int curlRes = _curl.perform();
        long status = _curl.getStatusCode();
        _learnAuthMethods();
        // Any answer from the server: it is still there (ConnectionFailures).
        // A status counts even with a transport error: a server that sends
        // 413 and closes during a PUT answered.
        if (status != 0 || (!Curl::wasCancelled(curlRes) && !Curl::isConnectionError(curlRes)))
            _connectionFailures.answered();

        if (Curl::wasCancelled(curlRes))
        {
            debugf("  stopped by START: %s\n", urlWithoutCredentials(_curl.getURL()).c_str());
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
            _curl.printCertificateHelp(displayName().c_str(), curlRes, true);
            _fatalError = true;
            return curlRes;
        }
        if (_curl.tlsVersionRefused(curlRes))
        {
            _curl.printTlsVersionHelp(displayName());
            _fatalError = true;
            return curlRes;
        }
        // Past the in-memory cap: it would stop there again (curl.cpp says so).
        if (_curl.responseTooLarge())
            return curlRes;
        if (curlRes != 0)
        {
            printf("  Network error (attempt %d/3):\n", attempt + 1);
            printf("    %s\n", curl_easy_strerror((CURLcode)curlRes));
            debugf("  %s\n", urlWithoutCredentials(_curl.getURL()).c_str());
            if (attempt < 2)
            {
                _curl.rewindDownloadFile();
                svcSleepThread(2000000000LL);
                continue;
            }
            if (status == 0)
                _countConnectionFailure(curlRes);
            return curlRes;
        }

        switch (webdavStatusAction(status, expectedStatus, attempt < 2, _connecting))
        {
        case WEBDAV_STATUS_OK:
            return 0;
        case WEBDAV_STATUS_EXPECTED:
            // A status the caller asked about is its business to report, not
            // an error to announce here — see expectedStatus in the header.
            // Checked before the login: a server refusing Depth: infinity
            // answers 403 to an account it has just let in.
            debugf("  HTTP %ld (expected by the caller) for %s\n", status,
                   urlWithoutCredentials(_curl.getURL()).c_str());
            return (int)status;
        case WEBDAV_STATUS_AUTH_FATAL:
            printf(CONSOLE_RED "  FATAL: WebDAV authentication failed (HTTP %ld)."
                   CONSOLE_RESET "\n", status);
            printf("  Check Url, User and Password in 3DSync.ini.\n");
            debugf("  %s\n", urlWithoutCredentials(_curl.getURL()).c_str());
            _fatalError = true;
            return (int)status;
        case WEBDAV_STATUS_RETRY:
            printf("  WebDAV busy (HTTP %ld), waiting 5 seconds...\n", status);
            _curl.rewindDownloadFile();
            svcSleepThread(5000000000LL);
            continue;
        case WEBDAV_STATUS_ERROR:
        default:
            printf(CONSOLE_RED "  WebDAV error: HTTP %ld" CONSOLE_RESET "\n", status);
            debugf("  HTTP %ld for %s\n", status, urlWithoutCredentials(_curl.getURL()).c_str());
            return (int)status;
        }
    }
    debugf("  giving up on %s after 3 attempts\n", urlWithoutCredentials(_curl.getURL()).c_str());
    return -1;
}

void WebDavRemote::_countConnectionFailure(int curlRes)
{
    if (!Curl::isConnectionError(curlRes) || !_connectionFailures.gaveUp((long long)time(NULL)))
        return;
    printf(CONSOLE_RED "  FATAL: %s is unreachable." CONSOLE_RESET "\n",
           displayName().c_str());
    debugf("  %d requests in a row failed to reach the server\n",
           _connectionFailures.count());
    _fatalError = true;
}

bool WebDavRemote::connect()
{
    std::vector<DavEntry> entries;
    _connecting = true;
    bool reached = _propfind("", "0", entries);
    _connecting = false;
    if (!reached)
    {
        printf("%s: cannot reach %s\n", displayName().c_str(),
               urlWithoutCredentials(_baseUrl).c_str());
        return false;
    }
    return true;
}

bool WebDavRemote::_propfind(const std::string &path, const char *depth,
                             std::vector<DavEntry> &out, std::string *rawBody,
                             long expectedStatus)
{
    std::string depthHeader = std::string("Depth: ") + depth;
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, depthHeader.c_str());
    headers = curl_slist_append(headers, "Content-Type: application/xml; charset=utf-8");

    // The root of the listing, as the server will spell it in the hrefs.
    std::string requestPath = path;
    while (!requestPath.empty() && requestPath[0] == '/')
        requestPath.erase(0, 1);
    std::string rootHref = _basePath + requestPath;
    if (!rootHref.empty() && rootHref[rootHref.size() - 1] != '/')
        rootHref += '/';

    _prepare();
    _curl.setURL(_urlFor(requestPath.empty() ? "" : requestPath + "/"));
    _curl.setHeaders(headers);
    _curl.setCustomRequest("PROPFIND");
    _curl.setPostData(PROPFIND_BODY);

    int res = _performWithRetry(NULL, expectedStatus);
    long status = _curl.getStatusCode();
    std::string body = _curl.getResponse();
    curl_slist_free_all(headers);

    if (res != 0)
    {
        // Apache and Nextcloud refuse infinite depth; remember and let the
        // caller walk the tree one level at a time instead.
        // So is a whole tree too large to hold (Curl::responseTooLarge()).
        if (strcmp(depth, "infinity") == 0 &&
            (webdavStatusExpected(status, WEBDAV_EXPECT_DEPTH_REFUSAL) ||
             _curl.responseTooLarge()))
        {
            debugf("PROPFIND Depth: %s on \"%s\" refused with HTTP %ld\n", depth,
                   printableName(requestPath).c_str(), status);
            _noInfiniteDepth = true;
            return false;
        }
        debugf("PROPFIND Depth: %s on \"%s\" failed with %d (HTTP %ld)\n", depth,
               printableName(requestPath).c_str(), res, status);
        return false;
    }

    if (rawBody)
        *rawBody = body;
    std::string firstHref;
    int matched = parseDavResponses(body, rootHref, out, &firstHref);
    // A 207 always describes the folder it was sent to, so not even that
    // under rootHref means the hrefs are spelled some other way.  Taken as an
    // empty folder it would upload everything again on every run.
    if (matched == 0 && strcmp(depth, "0") != 0)
    {
        printf("%s: the server's listing of \"%s\" names\n", displayName().c_str(),
               printableName(requestPath).c_str());
        printf("  no path under %s;\n", printableName(rootHref).c_str());
        printf("  it names %s.  Check the path in Url=.\n",
               firstHref.empty() ? "nothing" : printableName(firstHref).c_str());
        debugf("PROPFIND on \"%s\" matched nothing below \"%s\" in %d bytes\n",
               printableName(requestPath).c_str(), printableName(rootHref).c_str(),
               (int)body.size());
        return false;
    }
    return true;
}

bool WebDavRemote::_mkcol(const std::string &path)
{
    _prepare();
    _curl.setURL(_urlFor(path + "/"));
    _curl.setCustomRequest("MKCOL");

    int res = _performWithRetry(NULL, WEBDAV_MKCOL_EXISTS_STATUS);
    long status = _curl.getStatusCode();

    switch (webdavMkcolResult(res, status))
    {
    case WEBDAV_MKCOL_CREATED:
        _collections.insert(path);
        return true;
    case WEBDAV_MKCOL_EXISTS:
        // Already there, which is exactly what was wanted.
        debugf("MKCOL \"%s\": already exists\n", path.c_str());
        _collections.insert(path);
        return true;
    case WEBDAV_MKCOL_FAILED:
    default:
        printf("WebDAV: cannot create (HTTP %ld)\n", status);
        printf("  %s\n", path.c_str());
        debugf("MKCOL returned %d\n", res);
        return false;
    }
}

std::string WebDavRemote::ensureRoot(const std::string &remoteName)
{
    std::string root = normalizeRemotePath(remoteName);
    if (root.empty())
        return root;

    // MKCOL only creates one level at a time.
    size_t pos = 0;
    while (pos != std::string::npos)
    {
        pos = root.find('/', pos + 1);
        std::string part = (pos == std::string::npos) ? root : root.substr(0, pos);
        if (_collections.count(part))
            continue;
        if (!_mkcol(part))
            return "";
    }
    return root;
}

// A Depth 0 PROPFIND: 207 if the collection is there, 404 if not, which is
// an answer here rather than an error.
std::string WebDavRemote::findRoot(const std::string &remoteName)
{
    std::string root = normalizeRemotePath(remoteName);
    if (root.empty() || _collections.count(root))
        return root;
    std::vector<DavEntry> entries;
    if (!_propfind(root, "0", entries, NULL, 404))
        return "";
    _collections.insert(root);
    return root;
}

bool WebDavRemote::_listDepthOne(const std::string &root, const std::string &prefix,
                                 std::map<std::string, RemoteFileInfo> &out)
{
    std::vector<DavEntry> entries;
    if (!_propfind(root, "1", entries))
        return false;

    for (auto &entry : entries)
    {
        std::string childPath = root + entry.relPath;
        std::string childRel = prefix + entry.relPath;

        if (entry.isCollection)
        {
            const char *why = _limits.refuse(childRel);
            if (why)
            {
                printf("WebDAV: %s;\n  listing stopped.\n", why);
                return false;
            }
            _collections.insert(normalizeRemotePath(childPath));
            if (!_listDepthOne(childPath, childRel, out))
                return false;
            continue;
        }

        if (isTransferLeftover(childRel))
            continue;

        RemoteFileInfo info;
        info.id = childPath;
        info.relPath = childRel;
        info.tag = entry.tag;
        info.size = entry.size;
        out[childRel] = info;
    }
    return true;
}

bool WebDavRemote::list(const std::string &root, const ExtensionFilter &filter,
                        std::map<std::string, RemoteFileInfo> &out)
{
    (void)filter; // every file costs the same here, filtered or not
    _limits = RemoteListLimits();
    if (!_noInfiniteDepth)
    {
        std::vector<DavEntry> entries;
        if (_propfind(root, "infinity", entries, NULL, WEBDAV_EXPECT_DEPTH_REFUSAL))
        {
            for (auto &entry : entries)
            {
                if (entry.isCollection)
                {
                    _collections.insert(normalizeRemotePath(root + entry.relPath));
                    continue;
                }
                if (isTransferLeftover(entry.relPath))
                    continue;

                RemoteFileInfo info;
                info.id = root + entry.relPath;
                info.relPath = entry.relPath;
                info.tag = entry.tag;
                info.size = entry.size;
                out[entry.relPath] = info;
            }
            return true;
        }
        if (_fatalError)
            return false;
        if (!_noInfiniteDepth)
        {
            debugf("infinite-depth listing of \"%s\" failed for another reason "
                   "than depth\n", root.c_str());
            return false; // a real failure, not a depth restriction
        }
        printf("  Server refuses Depth: infinity;\n");
        printf("  listing one folder at a time.\n");
    }
    return _listDepthOne(root, "", out);
}

bool WebDavRemote::download(const RemoteFileInfo &file, const std::string &localPath)
{
    std::string tmpPath;
    FILE *fp = openTempFor(localPath, tmpPath);
    if (!fp)
        return false;

    _prepare();
    _curl.setURL(_urlFor(file.id));
    _curl.setDownloadFile(fp);

    int res = _performWithRetry();
    _curl.clearDownloadFile();

    if (res != 0)
    {
        fclose(fp);
        if (!Curl::wasCancelled(res) && !_fatalError) // START, or said once already
            printf("WebDAV: download failed for %s\n", file.id.c_str());
        debugf("  %d for %s\n", res, urlWithoutCredentials(_curl.getURL()).c_str());
        // A server error page was streamed into the temp file.
        debugFileBody("  error body", tmpPath);
        remove(tmpPath.c_str());
        return false;
    }
    DownloadCheck check;
    check.expectedSize = file.size;
    check.received = _curl.downloadedBytes();
    return finishDownload(fp, tmpPath, localPath, check);
}

bool WebDavRemote::upload(const std::string &root, const std::string &relPath,
                          const std::string &localPath, const RemoteFileInfo *existing,
                          std::string &outTag, std::string &outId)
{
    (void)existing;

    std::string remotePath = root + relPath;

    // Parent collections have to exist before a PUT.
    size_t slash = remotePath.rfind('/');
    if (slash != std::string::npos && slash > 0)
    {
        std::string parent = remotePath.substr(0, slash);
        if (ensureRoot(parent).empty())
            return false;
    }

    FILE *fp = fopen(localPath.c_str(), "rb");
    if (!fp)
    {
        printf("WebDAV: cannot read %s\n", localPath.c_str());
        debugErrno("fopen", localPath);
        return false;
    }

    curl_off_t size = -1;
    if (fseek(fp, 0, SEEK_END) == 0)
    {
        size = (curl_off_t)ftell(fp);
        rewind(fp);
    }

    // PUT beside the target, then MOVE over it: MOVE with Overwrite: T is
    // atomic server-side, so an interrupted upload never leaves a half-written
    // save in place.
    std::string tmpPath = remotePath + TEMP_SUFFIX;

    _prepare();
    _curl.setURL(_urlFor(tmpPath));
    _curl.setUploadFile(fp, size);

    int res = _performWithRetry(fp);
    fclose(fp);

    if (res != 0)
    {
        if (!Curl::wasCancelled(res) && !_fatalError) // START, or said once already
            printf("WebDAV: upload failed for %s\n", remotePath.c_str());
        debugf("  PUT of %s returned %d\n", tmpPath.c_str(), res);
        return false;
    }

    std::string destination = "Destination: " + _urlFor(remotePath);
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, destination.c_str());
    headers = curl_slist_append(headers, "Overwrite: T");

    _prepare();
    _curl.setURL(_urlFor(tmpPath));
    _curl.setHeaders(headers);
    _curl.setCustomRequest("MOVE");

    res = _performWithRetry();
    curl_slist_free_all(headers);

    if (res != 0)
    {
        printf("WebDAV: cannot move %s into place\n", tmpPath.c_str());
        debugf("  MOVE returned %d; the upload is left as %s\n", res,
               tmpPath.c_str());
        return false;
    }

    // Read the new ETag back so the manifest records what the server now
    // holds.  Depth 0 on a file answers with the file itself, which
    // parseDavResponses() skips as the listing root, so read it with
    // davSelfTag() — the same tag list() will report next time.
    std::vector<DavEntry> entries;
    std::string body;
    outTag = "";
    if (_propfind(remotePath, "0", entries, &body))
        outTag = davSelfTag(body);
    if (outTag.empty())
    {
        // The server answered without an ETag, size or date; fall back to a
        // local stamp so the next sync still has something to compare.
        debugf("no ETag for %s after upload, using a local size:mtime stamp\n",
               remotePath.c_str());
        struct stat st = {};
        if (stat(localPath.c_str(), &st) == 0)
        {
            char buf[48];
            snprintf(buf, sizeof(buf), "%lld:%lld", (long long)st.st_size,
                     (long long)st.st_mtime);
            outTag = buf;
        }
    }
    outId = remotePath;
    return true;
}
