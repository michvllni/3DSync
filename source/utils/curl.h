#ifndef UTILS_CURL_H
#define UTILS_CURL_H

#include <cstdio>
#include <string>

#include <curl/curl.h>

#include "certtrust.h"

// What a TLS connection of this handle checks and what it saw; curl.cpp.
struct TlsCheckState;

class Curl
{
public:
    Curl();
    ~Curl();
    Curl(const Curl &) = delete;
    Curl &operator=(const Curl &) = delete;
    void setURL(std::string URL);
    // How the server's TLS certificate is checked.  The default is against
    // the CA bundle in romfs, and its name against the host.  A WebDAV or FTP
    // remote may pin a key, bring its own CAs, or (VerifyTLS=false) not check
    // at all.  Survives reset().
    void setTrust(const TlsTrust &trust);

    // A failed certificate check (curl 60) or a CA bundle that could not be
    // loaded (77): not a network hiccup to retry, but a reason to stop.
    static bool isCertificateError(int curlCode);
    // Says why on the console: which remote, the 3DS's date (an unset clock
    // makes every certificate look expired or not yet valid), and, where the
    // remote allows it (canOptOut: WebDAV, FTP), the PinnedKey= line that
    // would trust the key the server presented.
    void printCertificateHelp(const char *remoteName, int curlCode, bool canOptOut) const;
    // A file transfer stopped part way because the user pressed START (see
    // utils/cancel.h): not a failure to retry or announce.
    static bool wasCancelled(int curlCode);
    // The server could not be reached, or the connection to it broke: no
    // name, no connection, a timeout, a send or receive that failed, a TLS
    // handshake cut off.  What ConnectionFailures (remoteparse.h) counts.
    // Not a certificate error, not a cancelled transfer, not a local one
    // such as a full SD card.
    static bool isConnectionError(int curlCode);
    // The last perform() stopped because the response passed the in-memory
    // cap (see _write_callback): the same request would stop again, so it is
    // not retried.
    bool responseTooLarge() const { return _responseTooLarge; }
    // The server refused the TLS handshake: no version as new as MinTLS=
    // (default 1.2) allows ("not within min/max boundaries"), or a fatal
    // alert during the handshake, which is how OpenSSL says the same (and
    // also how it says "no common cipher").  Retrying cannot help.
    bool tlsVersionRefused(int curlCode) const;
    // Says so on the console for remoteName: likely TLS 1.0/1.1 only, or no
    // 1.3 under MinTLS=1.3.  WebDAV and FTP only.
    void printTlsVersionHelp(const std::string &remoteName) const;
    // The last request was redirected somewhere _applyRedirectProtocols()
    // does not allow (an https request to http, ftp, ...), and so not sent
    // on.  True with the target in to, credentials left out.
    bool redirectRefused(int curlCode, std::string &to) const;
    // Says so on the console, for remoteName.  Retrying cannot help.
    static void printRedirectRefused(const std::string &remoteName, const std::string &to);
    // More than CURLOPT_MAXREDIRS hops (curl 47): a loop, not worth retrying.
    static void printTooManyRedirects(const std::string &remoteName);
    void setHeaders(curl_slist *headers);
    // Stream the request body from a FILE*.  When size >= 0 the body length is
    // announced with Content-Length; without it libcurl falls back to chunked
    // transfer encoding, which the Dropbox content endpoints reject.
    void setReadData(void *pointer, curl_off_t size = -1);
    void setPostData(const std::string &data);
    void resetToGet();

    // Restore the handle to the constructor defaults, dropping every option set
    // since.  Options are sticky on a libcurl handle, so a request style that
    // differs from the previous one (NOBODY, UPLOAD, WILDCARDMATCH, a custom
    // method, …) must start from a clean slate.
    void reset();

    // Credentials for protocols that authenticate per request (FTP, WebDAV).
    // methods is a CURLAUTH_* mask for HTTP.  CURLAUTH_ANY asks first and
    // answers the challenge; a single method is sent with the first request.
    void setUserPassword(const std::string &user, const std::string &password,
                         long methods = CURLAUTH_ANY);
    // OAuth bearer token, sent with every request until changed ("" stops
    // it).  libcurl drops it on a redirect to another host, which a header
    // set by hand would not have had done for it everywhere.
    void setBearerToken(const std::string &token);
    // Override the HTTP method (PROPFIND, MKCOL, DELETE, …).
    void setCustomRequest(const char *method);
    // Request headers only, no body (HTTP HEAD, or FTP MDTM/SIZE).
    void setNoBody(bool enabled);
    // Ask the server for the file's modification time; read with getFileTime().
    void setFileTime(bool enabled);
    // Stream a request body from a FILE* as an upload (HTTP PUT, FTP STOR).
    void setUploadFile(FILE *fp, curl_off_t size);
    // TLS level for FTP: CURLUSESSL_NONE / _TRY / _CONTROL / _ALL.
    void setUseSSL(long level);
    // Open a new connection for the next perform() instead of reusing one
    // from the cache.  Cleared by reset().
    void setFreshConnect(bool enabled);
    // FTP: NLST instead of LIST (names only).
    void setDirListOnly(bool enabled);
    // FTP: create missing directories on upload.
    void setCreateMissingDirs(bool enabled);
    // FTP: use active mode instead of passive.
    void setActiveMode(bool enabled);
    // FTP: commands to run after a successful transfer (RNFR/RNTO, DELE, …).
    // Prefix a command with '*' to ignore its failure.  Pass NULL to clear.
    void setPostQuote(curl_slist *commands);

    // Wildcard listing (FTP): the callback runs once per matched entry with a
    // struct curl_fileinfo *, and returns CURL_CHUNK_BGN_FUNC_SKIP to list
    // without transferring.  Clear it before any other request on this handle.
    typedef long (*ChunkBeginFn)(const void *transferInfo, void *userdata, int remains);
    void setWildcardMatch(ChunkBeginFn fn, void *userdata);

    // Modification time from the last response, or -1 when unknown.
    long getFileTime() const;
    // Body length the server announced, or -1 when unknown.
    curl_off_t getContentLength() const;
    // Direct response body to a FILE* instead of the internal string buffer.
    // Call clearDownloadFile() after perform() to restore buffering mode.
    void setDownloadFile(FILE *fp);
    void clearDownloadFile();
    // Rewind and truncate the download target to 0 bytes.  perform() does
    // this before every request, so a retry never appends a fresh response to
    // a partial or error body.
    void rewindDownloadFile();
    // What the last response wrote to the download file, at most max bytes:
    // an error body (a Drive 403's reason) went there instead of into
    // getResponse().
    std::string downloadedBody(size_t max) const;
    // Bytes of the last response written to the download file, which
    // finishDownload() checks against what reached the card.
    long long downloadedBytes() const { return _downloaded; }
    // Override the HTTP method to PATCH (body still set via setPostData).
    // Call clearCustomRequest() after perform() to reset.
    void setPatch();
    void clearCustomRequest();
    int perform();
    std::string getResponse() const;
    // The URL of the last request, for error messages that have to name it.
    std::string getURL() const;
    long getStatusCode() const;
    // CURLAUTH_* methods the server offered in a 401 during the last
    // perform(), 0 if it never asked.
    long getAuthOffered() const;
    // Case-insensitive, of the final response only (not a redirect hop's),
    // matched as a whole header name at the start of a line (e.g. "Date").
    std::string getResponseHeader(const std::string &name) const;

private:
    CURL *_curl;
    std::string _postData;
    std::string _userPassword;
    std::string _responseData;
    std::string _bearer; // the token setBearerToken() was given
    bool _responseTooLarge = false;
    std::string _rawHeaders;
    // Kept so a failure can say which request failed: libcurl will not hand
    // back the URL once the handle has been reset.
    std::string _lastUrl;
    FILE *_downloadFile;
    // Bytes the write callback handed to _downloadFile in this request.
    long long _downloaded;
    // The request body is read from a file (an upload), which, like a body
    // streamed to _downloadFile, START may stop part way.
    bool _bodyFromFile;
    TlsCheckState *_tls;
    // libcurl's own words for the last failure (CURLOPT_ERRORBUFFER).
    char _errorBuffer[CURL_ERROR_SIZE];
    // CURLOPT_SSLVERSION was refused: perform() sends nothing.
    bool _optionRefused;
    void _applyRedirectProtocols();
    void _applyDefaults();
    static size_t _read_callback(void *ptr, size_t size, size_t nmemb, void *userdata);
    // Lets libcurl rewind a request body read from a file, which it must do to
    // resend it after an auth challenge (see setUploadFile()).
    static int _seek_callback(void *userdata, curl_off_t offset, int origin);
    static size_t _write_callback(void *data, size_t size, size_t nmemb, void *userdata);
    static size_t _header_callback(void *data, size_t size, size_t nmemb, void *userdata);
    // Aborts a file transfer once transferCancelled() says so.
    static int _progress_callback(void *userdata, curl_off_t dltotal, curl_off_t dlnow,
                                  curl_off_t ultotal, curl_off_t ulnow);
    // libcurl's own protocol trace, wired up only in debug mode.
    static int _trace_callback(CURL *handle, curl_infotype type, char *data,
                               size_t size, void *userdata);
};


#endif
