#ifndef MODULES_WEBDAVREMOTE_H
#define MODULES_WEBDAVREMOTE_H

#include <set>
#include <string>
#include <vector>

#include "../utils/curl.h"
#include "remoteparse.h"
#include "syncprovider.h"
#include "../utils/urlutil.h"

// WebDAV remote — Nextcloud/ownCloud, a NAS with WebDAV enabled, or any server
// speaking PROPFIND/MKCOL/PUT/MOVE.
//
// Listing uses PROPFIND with Depth: infinity where the server allows it and
// falls back to a Depth: 1 walk where it does not (Apache's mod_dav and
// Nextcloud both refuse infinite depth by default).  Change detection prefers
// the ETag and falls back to size plus Last-Modified.
class WebDavRemote : public SyncProvider
{
public:
    WebDavRemote(const std::string &baseUrl, const std::string &user,
                 const std::string &password, const TlsTrust &trust = TlsTrust());

    const char *name() const override { return "WebDAV"; }
    bool isExperimental() const override { return false; }
    // The URL without credentials: manifest.json is not sealed like the INI,
    // so a password written into Url= must not end up in it.
    std::string manifestPrefix() const override { return urlWithoutCredentials(_baseUrl); }
    bool connect() override;
    bool hasFatalError() const override;
    std::string ensureRoot(const std::string &remoteName) override;
    std::string findRoot(const std::string &remoteName) override;
    bool list(const std::string &root, const ExtensionFilter &filter,
              std::map<std::string, RemoteFileInfo> &out) override;
    bool download(const RemoteFileInfo &file, const std::string &localPath) override;
    bool upload(const std::string &root, const std::string &relPath,
                const std::string &localPath, const RemoteFileInfo *existing,
                std::string &outTag, std::string &outId) override;
    std::string serverTime() const override { return _lastServerTime; }

private:
    std::string _baseUrl;  // always ends with '/'
    std::string _basePath; // path component of _baseUrl, for href matching
    std::string _user;
    std::string _password;
    bool _fatalError;
    RemoteListLimits _limits; // reset by each list()
    bool _noInfiniteDepth; // set once a server rejects Depth: infinity
    bool _connecting;      // in connect(): a 403 there is a refused login
    ConnectionFailures _connectionFailures; // see remoteparse.h
    // CURLAUTH_ANY until the server's first 401 says which methods it takes;
    // CURLAUTH_BASIC from then on if Basic is the only one, so the
    // credentials go with the first request instead of after a challenge.
    long _authMethods;
    std::string _lastServerTime;
    // Collections known to exist, as normalizeRemotePath() spells them: made
    // or found by MKCOL, or seen in a listing.  Every upload makes sure of its
    // parent, and without this each one cost an MKCOL per level.
    std::set<std::string> _collections;
    Curl _curl;

    void _prepare();
    // After a request, settles _authMethods from what the server offered.
    void _learnAuthMethods();
    std::string _urlFor(const std::string &path) const;
    // perform() with back-off; maps HTTP status to fatal / transient / per-file.
    //
    // expectedStatus names one status the caller handles as a normal outcome
    // rather than a failure: it is still returned, and still explained through
    // debugf(), but it is not announced on the console.  MKCOL answers "the
    // folder is already there" with 405, on every sync after the first.  Or
    // WEBDAV_EXPECT_DEPTH_REFUSAL, for the Depth: infinity listing: 403 or 507.
    int _performWithRetry(FILE *uploadFile = NULL, long expectedStatus = 0);
    // After a request gave up on a network error: see ConnectionFailures.
    void _countConnectionFailure(int curlRes);
    // One PROPFIND at the given depth ("0", "1" or "infinity").
    // rawBody, when given, receives the response as sent; expectedStatus is
    // passed on to _performWithRetry().
    bool _propfind(const std::string &path, const char *depth,
                   std::vector<DavEntry> &out, std::string *rawBody = NULL,
                   long expectedStatus = 0);
    bool _listDepthOne(const std::string &root, const std::string &prefix,
                       std::map<std::string, RemoteFileInfo> &out);
    bool _mkcol(const std::string &path);
};

#endif
