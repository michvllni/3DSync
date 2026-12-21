#ifndef MODULES_REMOTEPARSE_H
#define MODULES_REMOTEPARSE_H

#include <map>
#include <string>
#include <vector>

#include "syncprovider.h"

// Response parsing and path building for the remotes, kept free of libcurl,
// libsmb2 and <3ds.h> so it can be exercised directly against recorded server
// responses in the host test build.  The providers are thin wrappers around
// these: everything that decides *what* a response means lives here.

// Change tag for a remote that offers no checksum, only a size and a time.
std::string sizeTimeTag(long long size, long long mtime);

// A size a listing gives as text (WebDAV's getcontentlength, Drive's "size"):
// plain decimal digits, else -1, unknown, which skips the size check rather
// than failing a download on a value the server garbled.
long long parseListedSize(const std::string &text);

// Bounds on one recursive listing (FTP, SMB, WebDAV one folder at a time,
// Drive), asked before each folder is entered.  Past REMOTE_MAX_DEPTH levels
// the 3DS's stack would run out; past REMOTE_MAX_FOLDERS folders a server
// (or two symlinks back to their parent, which Samba follows) would keep the
// listing busy for ever.  Either stops the listing: list() fails, and the
// engine leaves that remote out of the run.
const int REMOTE_MAX_DEPTH = 32;
const int REMOTE_MAX_FOLDERS = 4096;
class RemoteListLimits
{
public:
    RemoteListLimits() : _folders(0) {}
    // NULL if the listing may enter childRel (its path from the sync root,
    // "/a/b"), else why not, to print.  Counts the folder when it may.
    const char *refuse(const std::string &childRel);

private:
    int _folders;
};

// One <response> from a WebDAV multistatus body.
struct DavEntry
{
    std::string relPath; // relative to the PROPFIND root, '/'-prefixed
    std::string tag;
    bool isCollection;
    long long size; // getcontentlength, -1 when absent or unreadable
};

// Parse a multistatus body.  rootHref is the listing root as the server spells
// it in hrefs (path only, trailing slash), used to make paths relative; the
// root's own entry is skipped, as is anything outside it.  hrefs are
// XML-unescaped, then percent-decoded.  Returns how many <response>s lay
// under rootHref, the root's own included: 0 for a listing whose hrefs
// matched nothing.
// firstHref, if given, gets the first href seen, decoded, for a message.
int parseDavResponses(const std::string &xml, const std::string &rootHref,
                      std::vector<DavEntry> &out, std::string *firstHref = NULL);

// The change tag of the resource a Depth: 0 PROPFIND was sent to — the first
// <response>, which parseDavResponses() skips as "the root itself".  Computed
// the same way as a listed entry's tag, so a file read back after its upload
// matches what the next list() reports.  "" when the body has none.
std::string davSelfTag(const std::string &xml);

// MKCOL on a collection that already exists answers 405 Method Not Allowed
// (RFC 4918, 9.3.1).  For a sync that is the ordinary case — every run after
// the first, and every upload into an existing folder — so the request passes
// it to WebDavRemote::_performWithRetry() as expected, not as an error.
const long WEBDAV_MKCOL_EXISTS_STATUS = 405;

enum WebDavMkcolResult
{
    WEBDAV_MKCOL_CREATED,
    WEBDAV_MKCOL_EXISTS,
    WEBDAV_MKCOL_FAILED // 409 (a parent is missing), 403, 507, a network error…
};

// res is what WebDavRemote::_performWithRetry() returned: 0 for a 2xx,
// otherwise the HTTP status or a curl code.  status is the HTTP status.
WebDavMkcolResult webdavMkcolResult(int res, long status);

// What WebDavRemote::_performWithRetry() does with the answer to one attempt.
enum WebDavStatusAction
{
    WEBDAV_STATUS_OK,         // 2xx
    WEBDAV_STATUS_EXPECTED,   // a status the caller handles: returned, not announced
    WEBDAV_STATUS_AUTH_FATAL, // 401, or 403 while connecting: a refused login
    WEBDAV_STATUS_RETRY,      // 429 or 5xx with attempts left: wait and try again
    WEBDAV_STATUS_ERROR       // anything else: announced, returned, not fatal
};

// expectedStatus as _performWithRetry() takes it: 0 for none, a status, or
// WEBDAV_EXPECT_DEPTH_REFUSAL.  The expected check comes before the login
// check, so a 403 the caller asked about is never read as a refused login,
// and before the busy retry, so a 507 is not waited out twice.  A 403 ends
// the remote only while connecting (forbiddenIsFatal): after that it is one
// forbidden file or folder, an error for that one alone.
WebDavStatusAction webdavStatusAction(long status, long expectedStatus, bool attemptsLeft,
                                      bool forbiddenIsFatal = true);

// PROPFIND with Depth: infinity is optional for a server (RFC 4918, 9.1).
// Stock Apache mod_dav (DavDepthInfinity Off, its default) and many NAS
// refuse it with 403, Nextcloud with 507.  Passed as expectedStatus for that
// one request: either status is then the cue to list one folder at a time,
// while a 403 on any other request, the depth-one listing included, is still
// a refused login.
const long WEBDAV_EXPECT_DEPTH_REFUSAL = -1;

// Whether status is what the caller passed as expectedStatus.
bool webdavStatusExpected(long status, long expectedStatus);

// Parse the "entries" array of a Dropbox list_folder response.  root is the
// sync root as an absolute Dropbox path; entries outside it, folders, deleted
// entries and in-flight transfers are skipped.  Comparison of the root is
// case-insensitive because Dropbox paths are.
void parseDropboxEntries(const std::string &response, const std::string &root,
                         std::map<std::string, RemoteFileInfo> &out);

// ---------------------------------------------------------------------------
// What a Dropbox answer says about a path
// ---------------------------------------------------------------------------
// get_metadata and create_folder_v2 both describe the same thing in two
// shapes: a 2xx body naming what is there, or a 409 whose "error_summary" is a
// slash-separated reason.  Reading either one wrong is how a sync ends up
// writing into the wrong place, so the reading is here rather than inline.
enum DropboxPathState
{
    DROPBOX_PATH_FOLDER,     // a folder is there — created just now or already
    DROPBOX_PATH_NOT_FOLDER, // something else occupies the path (a file)
    DROPBOX_PATH_MISSING,    // nothing there yet (409 path/not_found)
    DROPBOX_PATH_ERROR       // malformed_path, no_write_permission, unreadable…
};

// status is what Dropbox::_performWithRetry() returned: 0 for a 2xx, otherwise
// the HTTP status.  response is the body that came with it.
DropboxPathState dropboxPathState(int status, const std::string &response);

// How much of the FTP session is protected.
enum FtpTlsMode
{
    FTP_TLS_NONE,     // plaintext — credentials cross the network in the clear
    FTP_TLS_TRY,      // AUTH TLS when the server offers it, plaintext otherwise
    FTP_TLS_REQUIRE,  // AUTH TLS or fail
    FTP_TLS_IMPLICIT  // ftps:// on port 990
};

// "anonymous" or "ftp", any case: the two names FTP servers take as an
// anonymous login, whose password is by convention not a secret.
bool isAnonymousFtpUser(const std::string &user);

// TLS=try asks for AUTH TLS and libcurl falls back to plaintext only when the
// server refuses AUTH itself.  Stock vsftpd (allow_anon_ssl=NO) accepts AUTH
// and then refuses an anonymous login inside the TLS session with 530, which
// reaches the provider as "login denied".  Whether to reconnect once without
// TLS: only for TLS=try, only for an anonymous login with no password, only
// on a denied login.  A named user never falls back — that would resend a
// real password in plaintext right after the server turned it down over TLS.
// Nor does "ftp" or "anonymous" with a Password=: some servers have a real
// account by that name, and an anonymous login needs none (libcurl then
// sends an empty PASS, which anonymous servers accept).  Pass the mode currently in effect, so once TLS has been dropped
// this says no again.
// Why a token request (refresh or check) failed, for the message: only an
// answer that rejects the token is the token's fault.  No HTTP status and a
// connection error (Curl::isConnectionError) means the server never
// answered (Wi-Fi, DNS, timeout); no status and any other curl error
// (certificate, ...) has been explained by the request itself.  A 5xx or
// 429 that outlasted the retries is the server's.
enum TokenFailure
{
    TOKEN_CANCELLED, // START was pressed
    TOKEN_UNREACHABLE,
    TOKEN_REPORTED,  // said already; add nothing
    TOKEN_REJECTED,  // 400 or 401: see the response's "error" for which
    TOKEN_SERVER,
    TOKEN_OTHER
};
TokenFailure classifyTokenFailure(long status, bool cancelled, bool connectionError);

bool ftpShouldRetryWithoutTls(FtpTlsMode mode, const std::string &user,
                              const std::string &password, bool loginDenied);

// An SMB session goes quiet while the 3DS waits on the user (a conflict prompt),
// works on another remote, or sleeps with the lid shut, and a server or the
// network in between may drop it meanwhile.  libsmb2 has no reconnect and
// answers a dead socket with the same -1 as a refusal, so the provider asks the
// server instead: an ECHO before the next request, when the session has been
// idle at least this long or the last request failed.  Seconds.
const long SMB_IDLE_PROBE_SECONDS = 30;

// Whether to ECHO before the next request.  A clock that went backwards (the
// 3DS's was set mid-run) counts as idle: the gap cannot be known.
bool smbShouldProbe(long long lastActivity, long long now, bool lastRequestFailed);

// What an FTP request was for, as far as a refusal is concerned.
enum FtpRequest
{
    FTP_REQUEST_LIST,   // listing a directory, including the Path= check in connect()
    FTP_REQUEST_UPLOAD, // STOR, which creates missing directories on the way
    FTP_REQUEST_FILE    // RETR of a listed file, or its MDTM/SIZE
};

// The two refusals that are about one path rather than the whole session.
enum FtpPathRefusal
{
    // A directory could not be entered or created.  libcurl CWDs into every
    // directory on the way and reports a 550 to any of them, or to the MKD it
    // sends for CURLOPT_FTP_CREATE_MISSING_DIRS, as CURLE_REMOTE_ACCESS_DENIED
    // — never as "not found".  FTP gives a missing directory and a forbidden
    // one the same 550, so this cannot tell them apart.
    FTP_REFUSED_DIRECTORY,
    // The directory is there but the file is not: CURLE_REMOTE_FILE_NOT_FOUND
    // or CURLE_FTP_COULDNT_RETR_FILE.
    FTP_REFUSED_FILE
};

enum FtpRefusalOutcome
{
    FTP_OUTCOME_EMPTY,     // nothing there yet: an empty listing, said only through debugf()
    FTP_OUTCOME_THIS_FILE, // this file fails and the run goes on; the caller reports it
    FTP_OUTCOME_FATAL      // stop the run
};

// A listing reads a refused directory as "nothing there yet": the sync folder
// is missing on every first sync, since FTP creates directories only when it
// uploads into them.  A forbidden folder then surfaces at upload, where the MKD
// or the STOR fails, and costs that one file — the other files and the other
// [Paths] entries may well be writable.  Reading a file that was just listed
// from a directory the server refuses is not a first-sync case, so it stops.
FtpRefusalOutcome ftpRefusalOutcome(FtpRequest request, FtpPathRefusal refusal);

// The commands that move an uploaded temp file over the real one: DELE (marked
// '*' so its failure is ignored — the file is absent on a first upload), RNFR,
// RNTO.  remotePath and tempPath are relative to the login directory; both are
// in the same directory.
//
// They are sent as CURLOPT_POSTQUOTE, which libcurl sends *after* it has CWD'd
// into the directory of the upload, so they name the file alone: a path from
// the login directory would be looked up below the directory the session is
// already in, and RNFR fails with 550.
std::vector<std::string> ftpReplaceCommands(const std::string &remotePath,
                                            const std::string &tempPath);

// Build an FTP URL for a path relative to the login directory.
std::string buildFtpUrl(bool implicitTls, const std::string &host, int port,
                        const std::string &path);

// A remote whose connection is gone for good — Wi-Fi dropped, the server
// went away, a port forward that swallows FTP data connections — would
// otherwise try every remaining file three times on a fresh connection.
// Each provider keeps one count: a request that used up its attempts on a
// connection error (Curl::isConnectionError(), and for HTTP no status
// either) adds one, and any answer from the server sets it back to 0,
// whatever the answer said.  The remote is given up on once at least
// REMOTE_UNREACHABLE_AFTER requests in a row failed *and* the first of them
// is REMOTE_UNREACHABLE_SECONDS old: with no route at all each request
// fails in a few seconds, and a Wi-Fi drop while the 3DS re-associates must
// not take every remote out of the run.  The provider then says the remote
// is unreachable and sets its fatal error, and the run goes on without it.
// A cancelled transfer (START), a certificate error and a refused login are
// not counted: they are handled before.  SMB fits the same rule its own way:
// a failed request makes the next one ECHO first, and a reconnect that then
// fails stops it (SmbRemote::_ensureSession()).
const int REMOTE_UNREACHABLE_AFTER = 2;
const long REMOTE_UNREACHABLE_SECONDS = 30;

class ConnectionFailures
{
public:
    ConnectionFailures() : _count(0), _since(0) {}
    // The server answered: the connection works.
    void answered() { _count = 0; }
    // A request gave up on connection errors at time now (seconds).  True
    // once the remote should be given up on.  A clock that went backwards
    // (set mid-run) counts as time passed.
    bool gaveUp(long long now)
    {
        if (_count == 0)
            _since = now;
        _count++;
        return _count >= REMOTE_UNREACHABLE_AFTER &&
               (now < _since || now - _since >= REMOTE_UNREACHABLE_SECONDS);
    }
    int count() const { return _count; }

private:
    int _count;
    long long _since;
};

// Google Drive's token refresh.  With a client secret (the user's own Google
// Cloud client) it goes to Google itself; without one it is 3DSync's own
// client, whose secret only the site's Worker holds, so it goes there with
// the refresh token alone, and the Worker answers like Google.  Sets url and
// returns the form-encoded body.
const char *const GOOGLE_TOKEN_URL = "https://oauth2.googleapis.com/token";
const char *const SHARED_GOOGLE_TOKEN_URL = "https://3dsync.vllni.dev/api/google/token";
std::string driveRefreshRequest(const std::string &clientId, const std::string &clientSecret,
                                const std::string &refreshToken, std::string &url);

// What Drive's _performWithRetry() does with an HTTP error.  reason is the
// first errors[].reason of the body ("" when there is none).
enum DriveErrorAction
{
    DRIVE_RETRY_RATE,   // 429, or a 403 rate-limit reason: wait 10 s, try again
    DRIVE_RETRY_SERVER, // 5xx: wait, try again
    DRIVE_REFRESH,      // 401 with a refresh token not yet used for this request
    DRIVE_FATAL_AUTH,   // 401 that a refresh did not cure, or cannot
    DRIVE_FATAL_ACCESS, // 403 for the whole account: API off, no permission
    DRIVE_THIS_FILE     // anything else, a 403 about this one file included
};
DriveErrorAction driveErrorAction(long status, const std::string &reason,
                                  bool attemptsLeft, bool canRefresh);

// A Drive item that has no bytes to sync: a Google Doc, Sheet, Slides,
// Form, shortcut… (application/vnd.google-apps.*, folders aside).  It has no
// md5Checksum and its download answers 403 fileNotDownloadable.
bool driveIsGoogleNative(const std::string &mimeType);

// The first errors[].reason in a Google API error body, or "".
std::string driveErrorReason(const std::string &body);

#endif
