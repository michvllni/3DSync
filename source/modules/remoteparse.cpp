#include "remoteparse.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../utils/json.h"
#include "../utils/pathutil.h"
#include "../utils/urlutil.h"
#include "../utils/xmlutil.h"

std::string sizeTimeTag(long long size, long long mtime)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%lld:%lld", size, mtime);
    return buf;
}

// A response's change tag: its ETag, or its size and modification time when
// the server sends none.  list() and the read-back after an upload must agree
// on it, or every uploaded file would look changed on the next sync.
static std::string davTag(const std::string &clean, size_t start, size_t end)
{
    std::string tag = normalizeEtag(xmlTagText(clean, "getetag", start, end));
    if (tag.empty())
        tag = xmlTagText(clean, "getcontentlength", start, end) + ":" +
              xmlTagText(clean, "getlastmodified", start, end);
    return tag;
}

std::string davSelfTag(const std::string &xml)
{
    std::string clean = stripXmlNamespaces(xml);
    size_t start = clean.find("<response");
    if (start == std::string::npos)
        return "";
    size_t end = clean.find("</response", start);
    if (end == std::string::npos)
        return "";
    std::string tag = davTag(clean, start, end);
    return tag == ":" ? "" : tag;
}

int parseDavResponses(const std::string &xml, const std::string &rootHref,
                      std::vector<DavEntry> &out, std::string *firstHref)
{
    std::string clean = stripXmlNamespaces(xml);
    size_t pos = 0;
    int matched = 0;

    while (true)
    {
        size_t start = clean.find("<response", pos);
        if (start == std::string::npos)
            break;
        size_t end = clean.find("</response", start);
        if (end == std::string::npos)
            break;
        pos = end + 1;

        // XML first ("A &amp; B.sav"), then the URL encoding inside it.
        std::string href = urlDecode(xmlUnescape(xmlTagText(clean, "href", start, end)));
        if (href.empty())
            continue;

        // Strip the scheme and host if the server returned an absolute URL.
        size_t schemeEnd = href.find("://");
        if (schemeEnd != std::string::npos)
        {
            size_t slash = href.find('/', schemeEnd + 3);
            href = (slash == std::string::npos) ? "/" : href.substr(slash);
        }

        // The root's own href may lack the trailing slash.
        if (firstHref && firstHref->empty())
            *firstHref = href;
        if (href.compare(0, rootHref.size(), rootHref) != 0 &&
            href + "/" != rootHref)
            continue; // outside the listing root
        matched++;
        if (href.size() < rootHref.size())
            continue; // the root itself, spelled without its slash

        std::string relPath = href.substr(rootHref.size());
        while (!relPath.empty() && relPath[relPath.size() - 1] == '/')
            relPath.erase(relPath.size() - 1);
        if (relPath.empty())
            continue; // the root itself

        DavEntry entry;
        entry.relPath = "/" + relPath;

        size_t collection = clean.find("<collection", start);
        entry.isCollection = (collection != std::string::npos && collection < end);

        entry.tag = davTag(clean, start, end);
        std::string length = xmlTagText(clean, "getcontentlength", start, end);
        entry.size = parseListedSize(length);
        out.push_back(entry);
    }
    return matched;
}

long long parseListedSize(const std::string &text)
{
    if (text.empty() || text.size() > 18) // 18 digits cannot overflow
        return -1;
    long long size = 0;
    for (char c : text)
    {
        if (c < '0' || c > '9')
            return -1;
        size = size * 10 + (c - '0');
    }
    return size;
}

const char *RemoteListLimits::refuse(const std::string &childRel)
{
    int depth = 0;
    for (char c : childRel)
        if (c == '/')
            depth++;
    if (depth > REMOTE_MAX_DEPTH)
        return "folders nested more than 32 deep";
    if (_folders >= REMOTE_MAX_FOLDERS)
        return "more than 4096 folders";
    _folders++;
    return NULL;
}

WebDavMkcolResult webdavMkcolResult(int res, long status)
{
    if (res == 0)
        return WEBDAV_MKCOL_CREATED;
    if (res == WEBDAV_MKCOL_EXISTS_STATUS && status == WEBDAV_MKCOL_EXISTS_STATUS)
        return WEBDAV_MKCOL_EXISTS;
    return WEBDAV_MKCOL_FAILED;
}

bool webdavStatusExpected(long status, long expectedStatus)
{
    if (expectedStatus == WEBDAV_EXPECT_DEPTH_REFUSAL)
        return status == 403 || status == 507;
    return expectedStatus > 0 && status == expectedStatus;
}

WebDavStatusAction webdavStatusAction(long status, long expectedStatus, bool attemptsLeft,
                                      bool forbiddenIsFatal)
{
    if (status >= 200 && status < 300)
        return WEBDAV_STATUS_OK;
    if (webdavStatusExpected(status, expectedStatus))
        return WEBDAV_STATUS_EXPECTED;
    if (status == 401 || (status == 403 && forbiddenIsFatal))
        return WEBDAV_STATUS_AUTH_FATAL;
    if (attemptsLeft && (status == 429 || (status >= 500 && status < 600)))
        return WEBDAV_STATUS_RETRY;
    return WEBDAV_STATUS_ERROR;
}

void parseDropboxEntries(const std::string &response, const std::string &root,
                         std::map<std::string, RemoteFileInfo> &out)
{
    std::vector<std::string> entries;
    jsonSplitArray(response, "entries", entries);

    for (auto &entry : entries)
    {
        if (jsonString(entry, ".tag") != "file")
            continue;

        std::string path = jsonString(entry, "path_display");
        if (path.empty())
            path = jsonString(entry, "path_lower");
        if (path.size() <= root.size())
            continue;

        // Dropbox paths are case-insensitive, so compare the root that way and
        // keep the server's spelling for the remainder.
        if (strncasecmp(path.c_str(), root.c_str(), root.size()) != 0)
            continue;

        std::string relPath = path.substr(root.size());
        if (relPath.empty() || relPath[0] != '/')
            continue;

        // Skip our own interrupted transfers.
        if (isTransferLeftover(relPath))
            continue;

        RemoteFileInfo info;
        // "rev:<rev>" pins the download to the revision listed here.
        std::string rev = jsonString(entry, "rev");
        info.id = rev.empty() ? path : ("rev:" + rev);
        info.relPath = relPath;
        info.tag = jsonString(entry, "content_hash");
        out[relPath] = info;
    }
}

DropboxPathState dropboxPathState(int status, const std::string &response)
{
    if (status == 0)
    {
        // get_metadata answers with the entry itself; create_folder_v2 wraps
        // it in "metadata".  Either way the first ".tag" describes the path.
        std::string tag = jsonString(response, ".tag");
        if (tag == "folder")
            return DROPBOX_PATH_FOLDER;
        if (tag.empty())
            return DROPBOX_PATH_ERROR; // a 2xx we cannot read is not a verdict
        return DROPBOX_PATH_NOT_FOLDER;
    }

    // Only 409 carries a reason worth reading; everything else (429, 5xx, a
    // network failure) says nothing about the path.
    if (status != 409)
        return DROPBOX_PATH_ERROR;

    // "path/not_found/.", "path/conflict/folder/.", "path/malformed_path/..."
    std::string reason = jsonString(response, "error_summary");
    if (reason.rfind("path/not_found", 0) == 0)
        return DROPBOX_PATH_MISSING;
    if (reason.rfind("path/conflict/folder", 0) == 0)
        return DROPBOX_PATH_FOLDER;
    if (reason.rfind("path/conflict/file", 0) == 0)
        return DROPBOX_PATH_NOT_FOLDER;
    return DROPBOX_PATH_ERROR;
}

bool isAnonymousFtpUser(const std::string &user)
{
    std::string lower;
    for (char c : user)
        lower += (char)tolower((unsigned char)c);
    return lower == "anonymous" || lower == "ftp";
}

bool smbShouldProbe(long long lastActivity, long long now, bool lastRequestFailed)
{
    return lastRequestFailed || now < lastActivity ||
           now - lastActivity >= SMB_IDLE_PROBE_SECONDS;
}

TokenFailure classifyTokenFailure(long status, bool cancelled, bool connectionError)
{
    if (cancelled)
        return TOKEN_CANCELLED;
    if (status == 0)
        return connectionError ? TOKEN_UNREACHABLE : TOKEN_REPORTED;
    if (status == 400 || status == 401)
        return TOKEN_REJECTED;
    if (status == 429 || (status >= 500 && status < 600))
        return TOKEN_SERVER;
    return TOKEN_OTHER;
}

bool ftpShouldRetryWithoutTls(FtpTlsMode mode, const std::string &user,
                              const std::string &password, bool loginDenied)
{
    return loginDenied && mode == FTP_TLS_TRY && isAnonymousFtpUser(user) && password.empty();
}

FtpRefusalOutcome ftpRefusalOutcome(FtpRequest request, FtpPathRefusal refusal)
{
    switch (request)
    {
    case FTP_REQUEST_LIST:
        return FTP_OUTCOME_EMPTY;
    case FTP_REQUEST_UPLOAD:
        return FTP_OUTCOME_THIS_FILE;
    case FTP_REQUEST_FILE:
    default:
        return refusal == FTP_REFUSED_FILE ? FTP_OUTCOME_THIS_FILE : FTP_OUTCOME_FATAL;
    }
}

std::vector<std::string> ftpReplaceCommands(const std::string &remotePath,
                                            const std::string &tempPath)
{
    std::string target = remotePath, temp = tempPath;
    size_t slash = target.rfind('/');
    if (slash != std::string::npos)
        target.erase(0, slash + 1);
    slash = temp.rfind('/');
    if (slash != std::string::npos)
        temp.erase(0, slash + 1);

    std::vector<std::string> out;
    out.push_back("*DELE " + target);
    out.push_back("RNFR " + temp);
    out.push_back("RNTO " + target);
    return out;
}

std::string buildFtpUrl(bool implicitTls, const std::string &host, int port,
                        const std::string &path)
{
    char portBuf[32];
    snprintf(portBuf, sizeof(portBuf), "%d", port);
    std::string url = (implicitTls ? "ftps://" : "ftp://") + host + ":" + portBuf + "/";
    return url + urlEncodePath(path);
}

// ---------------------------------------------------------------------------
// Google Drive token refresh
// ---------------------------------------------------------------------------
static std::string formValue(const std::string &value)
{
    // urlEncodePath() keeps '/', which refresh tokens contain ("1//0g…").
    std::string out;
    for (char c : urlEncodePath(value))
        out += c == '/' ? std::string("%2F") : std::string(1, c);
    return out;
}

std::string driveRefreshRequest(const std::string &clientId, const std::string &clientSecret,
                                const std::string &refreshToken, std::string &url)
{
    std::string body = "grant_type=refresh_token&refresh_token=" + formValue(refreshToken);
    if (clientSecret.empty())
    {
        url = SHARED_GOOGLE_TOKEN_URL;
        return body;
    }
    url = GOOGLE_TOKEN_URL;
    return body + "&client_id=" + formValue(clientId) + "&client_secret=" + formValue(clientSecret);
}

DriveErrorAction driveErrorAction(long status, const std::string &reason,
                                  bool attemptsLeft, bool canRefresh)
{
    bool rateLimited = status == 429 ||
                       (status == 403 && (reason == "rateLimitExceeded" ||
                                          reason == "userRateLimitExceeded"));
    if (rateLimited)
        return attemptsLeft ? DRIVE_RETRY_RATE : DRIVE_THIS_FILE;
    if (status >= 500 && status < 600)
        return attemptsLeft ? DRIVE_RETRY_SERVER : DRIVE_THIS_FILE;
    if (status == 401)
        return canRefresh ? DRIVE_REFRESH : DRIVE_FATAL_AUTH;
    if (status == 403)
    {
        // About this file alone: a Google Doc (no bytes), one flagged as
        // abuse, one drive.file was never given, one whose owner forbids
        // downloads.  Every other 403 says the same for every request.
        if (reason == "fileNotDownloadable" || reason == "cannotDownloadFile" ||
            reason == "cannotDownloadAbusiveFile" || reason == "appNotAuthorizedToFile" ||
            reason == "insufficientFilePermissions")
            return DRIVE_THIS_FILE;
        return DRIVE_FATAL_ACCESS;
    }
    return DRIVE_THIS_FILE;
}

bool driveIsGoogleNative(const std::string &mimeType)
{
    static const std::string prefix = "application/vnd.google-apps.";
    return mimeType.compare(0, prefix.size(), prefix) == 0 &&
           mimeType != "application/vnd.google-apps.folder";
}

std::string driveErrorReason(const std::string &body)
{
    std::vector<std::string> errors;
    jsonSplitArray(body, "errors", errors);
    return errors.empty() ? std::string() : jsonString(errors[0], "reason");
}
