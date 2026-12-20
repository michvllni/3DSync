#include "ftpremote.h"

#include <stdio.h>
#include <time.h>
#include <string.h>
#include <sys/stat.h>

#include <3ds.h>

#include "../sync/extfilter.h"
#include "../utils/cancel.h"
#include "../utils/debug.h"
#include "../utils/fsutil.h"
#include "../utils/pathutil.h"
#include "../utils/urlutil.h"
#include "remoteparse.h"

FtpRemote::FtpRemote(const std::string &host, int port, const std::string &user,
                     const std::string &password, const std::string &basePath,
                     FtpTlsMode tls, bool activeMode, const TlsTrust &trust)
    : _host(host), _port(port > 0 ? port : (tls == FTP_TLS_IMPLICIT ? 990 : 21)),
      _user(user), _password(password), _tls(tls), _tlsDropped(false), _activeMode(activeMode),
      _fatalError(false)
{
    // Strip the separators so paths can be joined without doubling them.
    _basePath = normalizeRemotePath(basePath);
    _curl.setTrust(trust);
}

std::string FtpRemote::manifestPrefix() const
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", _port);
    return "ftp://" + _host + ":" + buf;
}

bool FtpRemote::hasFatalError() const { return _fatalError; }

std::string FtpRemote::_urlFor(const std::string &path) const
{
    return buildFtpUrl(_tls == FTP_TLS_IMPLICIT, _host, _port, path);
}

FtpTlsMode FtpRemote::_effectiveTls() const
{
    return _tlsDropped ? FTP_TLS_NONE : _tls;
}

void FtpRemote::_prepare()
{
    _curl.reset();
    _curl.setUserPassword(_user, _password);
    _curl.setActiveMode(_activeMode);

    switch (_effectiveTls())
    {
    case FTP_TLS_TRY:
        _curl.setUseSSL(CURLUSESSL_TRY);
        break;
    case FTP_TLS_REQUIRE:
    // ftps:// already puts the control connection in TLS, but without ALL
    // libcurl goes on in plaintext when the server refuses PROT P for the
    // data connection: the save files would cross unprotected.
    case FTP_TLS_IMPLICIT:
        _curl.setUseSSL(CURLUSESSL_ALL);
        break;
    case FTP_TLS_NONE:
    default:
        break;
    }
}

// The curl codes that refuse one path rather than the session.
static bool pathRefusal(int res, FtpPathRefusal &out)
{
    switch (res)
    {
    case CURLE_REMOTE_ACCESS_DENIED:
        out = FTP_REFUSED_DIRECTORY;
        return true;
    case CURLE_REMOTE_FILE_NOT_FOUND:
    case CURLE_FTP_COULDNT_RETR_FILE:
        out = FTP_REFUSED_FILE;
        return true;
    default:
        return false;
    }
}

// A listing that failed only because the path is not there yet.
static bool nothingThereYet(int res)
{
    FtpPathRefusal refusal;
    return pathRefusal(res, refusal) &&
           ftpRefusalOutcome(FTP_REQUEST_LIST, refusal) == FTP_OUTCOME_EMPTY;
}

int FtpRemote::_performWithRetry(FtpRequest request, FILE *uploadFile)
{
    if (_fatalError)
        return -1;

    for (int attempt = 0; attempt < 3; attempt++)
    {
        if (attempt > 0 && uploadFile != NULL)
            rewind(uploadFile); // the previous attempt consumed part of the file

        int res = _curl.perform();
        // Any answer from the server: it is still there (ConnectionFailures).
        if (!Curl::wasCancelled(res) && !Curl::isConnectionError(res))
            _connectionFailures.answered();
        if (res == CURLE_OK)
        {
            std::string date = _curl.getResponseHeader("Date");
            if (!date.empty())
                _lastServerTime = date;
            return 0;
        }

        // A handshake cut off is retried below like any other; one the
        // server's TLS version refused would fail the same way every time.
        if (_curl.tlsVersionRefused(res))
        {
            _curl.printTlsVersionHelp(displayName());
            _fatalError = true;
            return res;
        }

        switch (res)
        {
        case CURLE_ABORTED_BY_CALLBACK: // see Curl::wasCancelled()
            debugf("  stopped by START: %s\n", _curl.getURL().c_str());
            return res;
        // Wrong credentials or no access to the tree — nothing else will work,
        // with one exception: see ftpShouldRetryWithoutTls().
        case CURLE_LOGIN_DENIED:
            if (ftpShouldRetryWithoutTls(_effectiveTls(), _user, _password, true))
            {
                // Stock vsftpd: AUTH TLS accepted, the anonymous login then
                // refused inside it.  Reconnect once without TLS — the handle
                // keeps this request's options, only USE_SSL changes — and
                // stay in plaintext for the run, since _prepare() reads
                // _tlsDropped from here on.  That also makes the check above
                // say no next time, so this cannot repeat.  Not a transient
                // failure, so it does not use up one of the three attempts.
                debugf("FTP: anonymous login refused over TLS on %s:%d; "
                       "using plaintext for the rest of this run\n",
                       _host.c_str(), _port);
                _tlsDropped = true;
                _curl.setUseSSL(CURLUSESSL_NONE);
                // The refused session negotiated TLS; never reuse it.
                _curl.setFreshConnect(true);
                if (uploadFile != NULL)
                    rewind(uploadFile);
                attempt--;
                continue;
            }
            printf(CONSOLE_RED "  FATAL: FTP login denied." CONSOLE_RESET "\n");
            if (isAnonymousFtpUser(_user))
            {
                // No User= in the INI means "anonymous": telling this user to
                // check a User and Password they never set says nothing.
                if (_password.empty())
                {
                    printf("  The server refused an anonymous login.\n");
                    printf("  Set User and Password if it needs an\n");
                    printf("  account.\n");
                }
                else
                {
                    // "ftp"/"anonymous" with a password: a real account by
                    // that name, or an anonymous login given a password it
                    // does not need.  Not retried in plaintext either way
                    // (ftpShouldRetryWithoutTls()).
                    printf("  The server refused \"%s\".\n",
                           printableName(_user).c_str());
                    printf("  For an account, check the Password.\n");
                    printf("  For an anonymous login, remove it.\n");
                }
                if (_tls == FTP_TLS_REQUIRE && _password.empty())
                {
                    // Stock vsftpd: "530 Anonymous sessions may not use
                    // encryption".  TLS=try with no Password reconnects
                    // without it.  Not offered under implicit (that would
                    // move a user off the strictest mode and port 990) nor
                    // with a Password (try would not fall back then).
                    printf("  Some servers refuse anonymous logins\n");
                    printf("  over TLS: TLS=try with no Password\n");
                    printf("  allows plaintext (the files are then\n");
                    printf("  unprotected).\n");
                }
            }
            else
            {
                printf("  Check User and Password in 3DSync.ini.\n");
                if (_tls == FTP_TLS_TRY)
                {
                    printf("  The server may refuse logins over TLS;\n");
                    printf("  TLS=none allows plaintext (unencrypted).\n");
                }
            }
            debugf("  curl %d on %s, TLS %s\n", res, _curl.getURL().c_str(),
                   _tlsDropped ? "dropped" : "as configured");
            _fatalError = true;
            return res;
        case CURLE_PEER_FAILED_VERIFICATION:
        case CURLE_SSL_CACERT_BADFILE:
            _curl.printCertificateHelp(displayName().c_str(), res, true);
            _fatalError = true;
            return res;
        case CURLE_USE_SSL_FAILED:
            printf(CONSOLE_RED "  FATAL: the server does not support FTPS." CONSOLE_RESET "\n");
            // Also exactly what someone stripping AUTH TLS causes: do not
            // make turning TLS off the only advice.
            printf("  If it does support TLS, something on the\n");
            printf("  network may be blocking it: keep TLS on.\n");
            printf("  Only for a server without TLS, on a\n");
            printf("  network you trust: TLS=none (password\n");
            printf("  and files unencrypted).\n");
            _fatalError = true;
            return res;
        case CURLE_COULDNT_RESOLVE_HOST:
            printf(CONSOLE_RED "  FATAL: cannot resolve %s." CONSOLE_RESET "\n", _host.c_str());
            _fatalError = true;
            return res;

        // A path refused — a CWD, the MKD before a STOR, or the file itself.
        // libcurl reports a refused CWD as "access denied", which is also
        // what a directory that does not exist yet looks like; what it means
        // depends on the request, see ftpRefusalOutcome().
        case CURLE_REMOTE_ACCESS_DENIED:
        case CURLE_REMOTE_FILE_NOT_FOUND:
        case CURLE_FTP_COULDNT_RETR_FILE:
        {
            FtpPathRefusal refusal = FTP_REFUSED_FILE;
            pathRefusal(res, refusal);
            switch (ftpRefusalOutcome(request, refusal))
            {
            case FTP_OUTCOME_EMPTY:
                debugf("%s: %s; read as nothing there yet\n", _curl.getURL().c_str(),
                       curl_easy_strerror((CURLcode)res));
                return res;
            case FTP_OUTCOME_THIS_FILE:
                // The caller says which file failed.
                debugf("%s: %s\n", _curl.getURL().c_str(),
                       curl_easy_strerror((CURLcode)res));
                return res;
            case FTP_OUTCOME_FATAL:
            default:
                printf(CONSOLE_RED "  FATAL: FTP server denied access to" CONSOLE_RESET "\n");
                printf(CONSOLE_RED "  a folder it just listed." CONSOLE_RESET "\n");
                debugf("  curl %d on %s\n", res, _curl.getURL().c_str());
                _fatalError = true;
                return res;
            }
        }

        // Transient: retry.
        default:
            if (_curl.responseTooLarge())
                return res; // it would stop there again (curl.cpp)
            printf("  FTP error: %s (attempt %d/3)\n", curl_easy_strerror((CURLcode)res),
                   attempt + 1);
            debugf("  curl %d on %s\n", res, _curl.getURL().c_str());
            if (attempt < 2)
            {
                // A download that stalled part way has written what arrived;
                // the retry starts the file again, on a new connection: the
                // old one may be the one that went quiet.  reset() clears it.
                _curl.rewindDownloadFile();
                _curl.setFreshConnect(true);
                svcSleepThread(2000000000LL);
                continue;
            }
            _countConnectionFailure(res);
            return res;
        }
    }
    return -1;
}

void FtpRemote::_countConnectionFailure(int curlRes)
{
    if (!Curl::isConnectionError(curlRes) || !_connectionFailures.gaveUp((long long)time(NULL)))
        return;
    printf(CONSOLE_RED "  FATAL: %s is unreachable." CONSOLE_RESET "\n",
           displayName().c_str());
    debugf("  %d requests in a row failed to reach the server\n",
           _connectionFailures.count());
    _fatalError = true;
}


bool FtpRemote::connect()
{
    // A listing of the base directory is the cheapest way to prove the
    // credentials work before any file is touched.
    _prepare();
    _curl.setURL(_urlFor(_basePath.empty() ? "" : _basePath + "/"));
    _curl.setDirListOnly(true);

    int res = _performWithRetry(FTP_REQUEST_LIST);
    if (res == CURLE_OK)
        return true;

    // The base directory may simply not exist yet; that is not a login
    // problem, and the first upload creates it.
    if (!_fatalError && nothingThereYet(res))
    {
        debugf("base directory \"%s\" is not listable yet, continuing\n",
               _basePath.c_str());
        return true;
    }

    printf("%s: cannot reach %s\n", displayName().c_str(), _host.c_str());
    return false;
}

std::string FtpRemote::ensureRoot(const std::string &remoteName)
{
    std::string root = normalizeRemotePath(remoteName);
    if (!_basePath.empty())
        root = normalizeRemotePath(_basePath + "/" + root);

    // Directories are created lazily on upload (CURLOPT_FTP_CREATE_MISSING_DIRS),
    // so nothing to do here beyond normalising the path.
    return root;
}

// A name-only listing, as connect() sends for Path=.  A refused one is
// "not there" (FTP cannot tell a missing folder from a forbidden one, and
// some servers refuse NLST of an empty folder); the caller then creates
// nothing it would not have created anyway.
std::string FtpRemote::findRoot(const std::string &remoteName)
{
    std::string root = ensureRoot(remoteName);
    _prepare();
    _curl.setURL(_urlFor(root + "/"));
    _curl.setDirListOnly(true);
    return _performWithRetry(FTP_REQUEST_LIST) == CURLE_OK ? root : "";
}

long FtpRemote::_onListEntry(const void *transferInfo, void *userdata, int remains)
{
    (void)remains;
    const struct curl_fileinfo *info = (const struct curl_fileinfo *)transferInfo;
    ListingContext *ctx = (ListingContext *)userdata;
    if (!info || !ctx || !info->filename)
        return CURL_CHUNK_BGN_FUNC_SKIP;

    std::string entryName(info->filename);
    if (entryName == "." || entryName == "..")
        return CURL_CHUNK_BGN_FUNC_SKIP;

    if (info->filetype == CURLFILETYPE_DIRECTORY)
        ctx->dirs.push_back(entryName);
    else if (info->filetype == CURLFILETYPE_FILE)
        ctx->files.push_back(entryName);

    // Listing only — never let libcurl start downloading the entry.
    return CURL_CHUNK_BGN_FUNC_SKIP;
}

std::string FtpRemote::_tagFor(const std::string &path, long long *sizeOut, int *resOut)
{
    _prepare();
    _curl.setURL(_urlFor(path));
    _curl.setNoBody(true);
    _curl.setFileTime(true);

    int res = _performWithRetry(FTP_REQUEST_FILE);
    if (resOut)
        *resOut = res;
    if (res != 0)
    {
        // The caller turns this into "upload failed" with nothing to explain it.
        debugf("MDTM/SIZE failed for %s (%d)\n", printableName(path).c_str(), res);
        return "";
    }

    curl_off_t size = _curl.getContentLength();
    long mtime = _curl.getFileTime();
    if (size < 0 || mtime < 0)
        debugf("%s: server reported size=%lld mtime=%ld — the change tag will "
               "not be reliable\n", printableName(path).c_str(), (long long)size, mtime);
    if (sizeOut)
        *sizeOut = (long long)(size < 0 ? -1 : size);
    return sizeTimeTag((long long)(size < 0 ? -1 : size), (long long)mtime);
}

bool FtpRemote::_listDir(const std::string &dirPath, const std::string &prefix,
                         const ExtensionFilter &filter,
                         std::map<std::string, RemoteFileInfo> &out)
{
    ListingContext ctx;

    // The wildcard is appended after encoding: percent-escaping it would leave
    // libcurl matching a literal "%2A" instead of listing the directory.
    std::string listUrl = dirPath.empty() ? _urlFor("") + "*"
                                          : _urlFor(dirPath) + "/*";

    _prepare();
    _curl.setURL(listUrl);
    _curl.setWildcardMatch(_onListEntry, &ctx);

    int res = _performWithRetry(FTP_REQUEST_LIST);
    _curl.setWildcardMatch(NULL, NULL);

    if (res != 0)
    {
        // A directory that does not exist yet simply has nothing in it.  The
        // sync folder is missing on every first sync: FTP creates directories
        // only when it uploads into them.
        if (!_fatalError && nothingThereYet(res))
        {
            debugf("nothing to list under \"%s\", treated as empty\n",
                   printableName(dirPath).c_str());
            return true;
        }
        debugf("listing \"%s\" failed with %d\n", printableName(dirPath).c_str(), res);
        return false;
    }
    debugf("\"%s\": %d file(s), %d dir(s)\n", printableName(dirPath).c_str(), (int)ctx.files.size(),
           (int)ctx.dirs.size());

    int filtered = 0;

    for (auto &fileName : ctx.files)
    {
        std::string childPath = dirPath.empty() ? fileName : dirPath + "/" + fileName;
        std::string childRel = prefix + "/" + fileName;

        // Skip our own interrupted transfers.
        if (isTransferLeftover(childRel))
            continue;
        if (!filter.matches(childRel))
        {
            filtered++;
            continue;
        }

        // curl refuses a control character in an FTP path, so its MDTM would
        // fail on every run.  Listed untagged, as the folders below are: the
        // engine reports it as an unsafe name.
        if (!isSafeRelativePath(childRel))
        {
            RemoteFileInfo unsafe;
            unsafe.relPath = childRel;
            out[childRel] = unsafe;
            continue;
        }

        RemoteFileInfo info;
        info.id = childPath;
        info.relPath = childRel;
        int tagRes = 0;
        info.tag = _tagFor(childPath, &info.size, &tagRes);
        if (info.tag.empty())
        {
            if (transferCancelled() || _fatalError)
                return false;
            // Refused for this file alone (gone since the listing, no read
            // permission, not a regular file): left out.  Missing from a
            // listing only ever means "send it again", never "delete it".
            if (tagRes == CURLE_REMOTE_FILE_NOT_FOUND ||
                tagRes == CURLE_REMOTE_ACCESS_DENIED)
            {
                printf("FTP: cannot read the size and date of\n  %s; left out.\n",
                       printableName(childRel).c_str());
                continue;
            }
            // Anything else may hit every file: an empty tag would read as
            // "changed" against the manifest, so no listing at all.
            printf("FTP: cannot read the size and date of\n  %s\n",
                   printableName(childRel).c_str());
            return false;
        }
        out[childRel] = info;
    }
    if (filtered > 0)
        debugf("\"%s\": %d file(s) left out by the filter, not tagged\n",
               printableName(dirPath).c_str(),
               filtered);

    for (auto &dirName : ctx.dirs)
    {
        std::string childPath = dirPath.empty() ? dirName : dirPath + "/" + dirName;
        std::string childRel = prefix + "/" + dirName;
        // curl refuses a control character in an FTP path, so entering such
        // a folder would fail the whole listing.  Listed under its own name
        // instead: the engine reports it as an unsafe name.
        if (!isSafeRelativePath(childRel))
        {
            RemoteFileInfo unsafe;
            unsafe.relPath = childRel;
            out[childRel] = unsafe;
            continue;
        }
        const char *why = _limits.refuse(childRel);
        if (why)
        {
            printf("FTP: %s;\n  listing stopped.\n", why);
            return false;
        }
        if (!_listDir(childPath, childRel, filter, out))
            return false;
    }
    return true;
}

bool FtpRemote::list(const std::string &root, const ExtensionFilter &filter,
                     std::map<std::string, RemoteFileInfo> &out)
{
    _limits = RemoteListLimits();
    return _listDir(root, "", filter, out);
}

bool FtpRemote::download(const RemoteFileInfo &file, const std::string &localPath)
{
    std::string tmpPath;
    FILE *fp = openTempFor(localPath, tmpPath);
    if (!fp)
        return false;

    _prepare();
    _curl.setURL(_urlFor(file.id));
    _curl.setDownloadFile(fp);

    int res = _performWithRetry(FTP_REQUEST_FILE);
    _curl.clearDownloadFile();

    if (res != 0)
    {
        fclose(fp);
        if (!Curl::wasCancelled(res) && !_fatalError) // START, or said once already
            printf("FTP: download failed for %s\n", file.id.c_str());
        debugf("  curl %d for %s\n", res, _curl.getURL().c_str());
        debugFileBody("  partial download", tmpPath);
        remove(tmpPath.c_str());
        return false;
    }
    DownloadCheck check;
    check.expectedSize = file.size;
    check.received = _curl.downloadedBytes();
    return finishDownload(fp, tmpPath, localPath, check);
}

bool FtpRemote::upload(const std::string &root, const std::string &relPath,
                       const std::string &localPath, const RemoteFileInfo *existing,
                       std::string &outTag, std::string &outId)
{
    (void)existing;

    std::string remotePath = root + relPath;
    std::string tmpRemote = remotePath + TEMP_SUFFIX;

    FILE *fp = fopen(localPath.c_str(), "rb");
    if (!fp)
    {
        printf("FTP: cannot read %s\n", localPath.c_str());
        debugErrno("fopen", localPath);
        return false;
    }

    curl_off_t size = -1;
    if (fseek(fp, 0, SEEK_END) == 0)
    {
        size = (curl_off_t)ftell(fp);
        rewind(fp);
    }

    // Upload beside the target and rename on success, so an interrupted
    // transfer cannot leave a truncated save on the server.  RNTO does not
    // replace on every server, so the old file is removed first.
    //
    // Invariant: the swap runs only after the server confirmed the whole
    // upload.  It is the post-quote of the STOR itself, and libcurl's
    // ftp_done() (checked in 8.4 and 8.24) sends a post-quote only when
    // nothing failed — a final reply other than 226/250 (the 426 vsftpd sent
    // for a RST-ended upload), a byte count short of the file, or a premature
    // end all set an error first and skip it.  A retry is a new STOR with the same rule.  Never move the
    // swap out of the transfer without keeping that: DELE removes the good
    // copy before RNFR puts the new one in its place.
    struct curl_slist *quote = NULL;
    for (auto &command : ftpReplaceCommands(remotePath, tmpRemote))
        quote = curl_slist_append(quote, command.c_str());

    _prepare();
    _curl.setURL(_urlFor(tmpRemote));
    _curl.setUploadFile(fp, size);
    _curl.setCreateMissingDirs(true);
    _curl.setPostQuote(quote);

    int res = _performWithRetry(FTP_REQUEST_UPLOAD, fp);

    _curl.setPostQuote(NULL);
    curl_slist_free_all(quote);
    fclose(fp);

    if (res != 0)
    {
        if (!Curl::wasCancelled(res) && !_fatalError) // START, or said once already
            printf("FTP: upload failed for\n  %s\n", remotePath.c_str());
        if (res == CURLE_REMOTE_ACCESS_DENIED)
        {
            // A CWD or MKD on the way was refused.  Listing read the same 550
            // as "not there yet", so this is where a folder the account may
            // not write to shows up.  Once per folder: every file in it fails
            // the same way.
            size_t slash = remotePath.rfind('/');
            std::string dir = (slash == std::string::npos) ? "" : remotePath.substr(0, slash);
            if (_refusedDirs.insert(dir).second)
            {
                printf(CONSOLE_RED "  The server would not create or enter" CONSOLE_RESET "\n");
                printf(CONSOLE_RED "  the folder:" CONSOLE_RESET "\n");
                printf("    %s\n", dir.c_str());
                printf("  Check the FTP account may write there.\n");
                if (isAnonymousFtpUser(_user))
                {
                    // The usual anonymous setup: read-only except for one
                    // upload folder, which Path= has to point into.
                    printf("  Anonymous FTP often allows uploads\n");
                    printf("  only in one folder, such as pub —\n");
                    printf("  set Path= in 3DSync.ini.\n");
                }
            }
        }
        debugf("  curl %d; the DELE/RNFR/RNTO quote may also have failed\n", res);
        return false;
    }

    outTag = _tagFor(remotePath);
    outId = remotePath;
    if (outTag.empty())
        printf("FTP: could not read the timestamp of\n  %s\n  after uploading it.\n",
               remotePath.c_str());
    return !outTag.empty();
}
