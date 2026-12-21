#ifndef MODULES_GOOGLEDRIVE_H
#define MODULES_GOOGLEDRIVE_H

#include <ctime>
#include <map>
#include <string>
#include <vector>

#include "../utils/curl.h"
#include "remoteparse.h"
#include "syncprovider.h"

// Metadata for one file returned by the Drive files.list API.
struct DriveFileInfo
{
    std::string id;
    std::string name;          // bare file name (no path)
    std::string relPath;       // relative path from the listing root (set by listFolderRecursive)
    std::string modifiedTime;  // RFC 3339 string from Drive
    std::string md5;           // md5Checksum (empty for Google-native types)
    long long   size;          // bytes, or -1 (Google-native types list none)
    bool        isFolder;
    DriveFileInfo() : size(-1), isFolder(false) {}
};

// An update up to this size is sent as one multipart PATCH, built in memory;
// anything larger, and every new file, is streamed through a resumable session.
const long long DRIVE_MULTIPART_MAX = 1024 * 1024;

class GoogleDrive : public SyncProvider
{
public:
    // Refresh-token based construction (preferred): exchanges refresh token for
    // access token on first use.  clientId, clientSecret, and refreshToken come
    // from the [GoogleDrive] section of the INI.  For backwards compatibility a
    // pre-existing access token can be supplied via directToken.
    GoogleDrive(const std::string &clientId, const std::string &clientSecret,
                const std::string &refreshToken, const std::string &folderId = std::string(),
                const std::string &directToken = std::string());
    ~GoogleDrive() {}

    // --- SyncProvider ---
    const char *name() const override { return "Drive"; }
    std::string manifestPrefix() const override { return "drive"; }
    // The original backend: bidirectional sync here has been in use longest.
    bool isExperimental() const override { return false; }
    bool connect() override { return ensureToken(); }
    bool hasFatalError() const override;
    std::string ensureRoot(const std::string &remoteName) override;
    bool list(const std::string &root, const ExtensionFilter &filter,
              std::map<std::string, RemoteFileInfo> &out) override;
    bool download(const RemoteFileInfo &file, const std::string &localPath) override;
    bool upload(const std::string &root, const std::string &relPath,
                const std::string &localPath, const RemoteFileInfo *existing,
                std::string &outTag, std::string &outId) override;
    // Drive tags are MD5 checksums, so a local MD5 is directly comparable.
    std::string localTag(const std::string &localPath) override;
    std::string serverTime() const override { return _lastServerTime; }
    bool hasLegacyUpload(const std::string &remoteName) const override;
    bool legacyUpload(const std::string &localBase, const std::string &remoteName,
                      const std::vector<std::string> &files, SyncUi &ui,
                      SyncSummary &summary, const std::string &label) override;

    // Ensures the access token is valid; call once before any sync operations.
    bool ensureToken();

    // Folder.<name>= from the INI: entry name (lowercased) -> the Drive folder
    // chosen for it in the configurator.  ensureRoot() returns such a folder
    // as it is, with no lookup by name above it, and legacyUpload() leaves
    // such an entry to the n-way sync, which uploads into it.
    void setPathFolders(const std::map<std::string, std::string> &folders) { _pathFolders = folders; }

    // Resolve (and create if missing) a '/'-separated folder path under _folderId.
    // Returns the Drive folder ID of the deepest component, or "" on failure.
    std::string ensureFolderPath(const std::string &path);

    // Recursively list all non-folder files under folderId.
    // Returns map<relPath, DriveFileInfo> where relPath starts with '/'.
    std::map<std::string, DriveFileInfo> listFolderRecursive(const std::string &folderId);

    // Upload a local file to a Drive folder (creates or overwrites).
    // relPath is the path relative to the sync root (e.g. "/saves/Game/001.sav").
    // rootFolderId is the ID of the sync-root Drive folder.
    // existingId: if non-empty, update that Drive file instead of creating;
    // one that is gone (404) is created again.  A new file, or one over
    // DRIVE_MULTIPART_MAX, goes through a resumable session streamed from the
    // card, so a create whose answer was lost is never sent twice.
    // Returns the Drive file ID and fills outMd5 with the md5Checksum from Drive.
    std::string syncUpload(const std::string &rootFolderId,
                           const std::string &relPath,
                           const std::string &localPath,
                           const std::string &existingId,
                           std::string &outMd5);

    // Download a Drive file to localPath using a temp file + atomic rename.
    bool downloadFile(const DriveFileInfo &file, const std::string &localPath);

    // Date header value from the most recent API response (RFC 7231 format).
    // Use to detect 3DS clock skew.
    std::string getServerTime() const;

private:
    std::string _token;
    std::string _clientId;
    std::string _clientSecret;
    std::string _refreshToken;
    std::string _folderId;
    std::string _lastServerTime;
    int         _uploadCount;
    Curl        _curl;
    // Token refreshes only: a 401 in the middle of a request refreshes here
    // and retries that request, whose URL, body and file _curl still holds.
    Curl        _tokenCurl;
    // osGetTime() of the last successful refresh, 0 for none: a token not a
    // minute old that is refused is not one that ran out, and refreshing it
    // again for every request would only hammer the token endpoint.
    unsigned long long _lastRefreshMs = 0;
    std::map<std::string, std::string> _folderCache;
    std::map<std::string, std::string> _pathFolders;

    bool        _refreshAccessToken();
    // A folder chosen for an entry: "" with a red line when it can no longer
    // be used (deleted, trashed, not shared with 3DSync any more).
    std::string _checkChosenFolder(const std::string &remoteName, const std::string &folderId);
    bool        _fatalError;
    ConnectionFailures _connectionFailures; // see remoteparse.h
    bool        _listStopped; // a limit or a failed page stopped the listing
    RemoteListLimits _limits;  // reset by each listFolderRecursive()
    // Find or create a single folder segment; returns folder ID or "".
    std::string _findOrCreateFolder(const std::string &name, const std::string &parentId);
    // Raw Drive files.list for one folder (non-recursive, handles pagination).
    std::vector<DriveFileInfo> _listFolderContents(const std::string &folderId);
    // Recursive helper used by listFolderRecursive.
    void        _listFolderRecursiveImpl(const std::string &folderId,
                                         const std::string &prefix,
                                         std::map<std::string, DriveFileInfo> &result);
    // perform() on handle c, with up to 3 attempts: waits out 429, rate-limit
    // 403s and 5xx, refreshes the token once on a 401 (DRIVE_REQ_AUTH), and
    // classifies the rest through driveErrorAction().  DRIVE_REQ_ONCE sends
    // a body streamed from a file: one attempt, the caller decides what next.
    // 0 on success, an HTTP status or curl code for this request alone, or
    // negative after a fatal error.
    enum { DRIVE_REQ_AUTH = 1, DRIVE_REQ_ONCE = 2 };
    int         _performOn(Curl &c, int flags);
    int         _performWithRetry() { return _performOn(_curl, DRIVE_REQ_AUTH); }
    // The bytes of a new file, or of a large update, through a resumable
    // session; response gets the final answer (id, md5Checksum).
    int         _resumableUpload(const std::string &existingId, const std::string &fileName,
                                 const std::string &parentId, const std::string &localPath,
                                 long long size, std::string &response);
    // Whether a session whose last PUT broke off has all the bytes after all;
    // 0 with response set when it has.
    int         _querySession(const std::string &sessionUrl, long long size,
                              std::string &response);
    // A small update in one multipart PATCH, which is safe to send again.
    int         _multipartUpdate(const std::string &existingId, const std::string &fileName,
                                 const std::string &localPath, std::string &response);
    // After a request gave up on a network error: see ConnectionFailures.
    void         _countConnectionFailure(int curlRes);

    std::string _urlEncode(const std::string &value);
    std::string _driveFileName(std::string path);
    std::string _readFile(FILE *file);
};

#endif
