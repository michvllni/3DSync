#include "curl.h"
#include "pathutil.h"
#include "urlutil.h"

#include <algorithm>
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include <3ds.h>
#include <mbedtls/sha256.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <time.h>

#include "../version.h"
#include "cancel.h"
#include "debug.h"

// ---------------------------------------------------------------------------
// Closing a socket gracefully
// ---------------------------------------------------------------------------
// A plain close on the 3DS ends a TCP connection with a RST rather than a FIN,
// discarding whatever is still in the send buffer.  An FTP upload in stream
// mode has no end-of-file marker but the client's close, so vsftpd read the
// RST as a failed transfer: "426 Failure reading network stream", with the
// file short by whatever had not left the console yet.  So: send the FIN
// after the buffered data (shutdown), wait briefly for the peer to close its
// side, then close.  The wait is bounded, so a peer that never answers costs
// at most CLOSE_DRAIN_MS.
//
// libcurl calls this for every socket it opened — the control connection,
// the passive-mode data connection, every HTTP connection — but not for one
// it accepted, so the data connection of Mode=active still closes the old
// way.  For HTTP, whose responses carry their own length, it only makes the
// close polite.  SMB goes through libsmb2, not libcurl.
static const int CLOSE_DRAIN_MS = 1000;

static int _closeGracefully(void *clientp, curl_socket_t fd)
{
    (void)clientp;
    if (shutdown(fd, SHUT_WR) != 0)
        debugf("socket %d: shutdown failed (errno %d), closing anyway\n", (int)fd, errno);
    else
    {
        // Drain until the peer's FIN (recv() == 0), an error, or the deadline.
        // Unread data at close is the other thing that makes a stack send RST.
        char buf[512];
        int left = CLOSE_DRAIN_MS;
        while (left > 0)
        {
            struct pollfd p;
            p.fd = fd;
            p.events = POLLIN;
            p.revents = 0;
            u64 start = osGetTime();
            int ready = poll(&p, 1, left);
            left -= (int)(osGetTime() - start);
            if (ready < 0)
            {
                debugf("socket %d: poll failed (errno %d) while draining\n", (int)fd, errno);
                break;
            }
            if (ready == 0)
                continue; // timed out; the loop condition ends it
            ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n <= 0)
            {
                if (n < 0)
                    debugf("socket %d: recv failed (errno %d) while draining\n", (int)fd,
                           errno);
                break;
            }
        }
        if (left <= 0)
            debugf("socket %d: peer did not close within %d ms\n", (int)fd, CLOSE_DRAIN_MS);
    }
    return closesocket(fd);
}

// ---------------------------------------------------------------------------
// Certificate checking
// ---------------------------------------------------------------------------
// The CA bundle is curl's extract of Mozilla's (romfs/cacert.pem), parsed once
// per app run and kept: libcurl's mbedTLS backend would otherwise parse the
// whole file again for every connection, and FTPS opens one per transfer.  It
// is handed to each connection through CURLOPT_SSL_CTX_FUNCTION.  Only the
// worker thread uses libcurl, so the lazy load needs no lock.
static const char *const CA_BUNDLE = "romfs:/cacert.pem";
static mbedtls_x509_crt g_caChain;
static int g_caState = 0; // 0 not tried, 1 loaded, -1 failed

static const mbedtls_x509_crt *caChain()
{
    if (g_caState == 0)
    {
        mbedtls_x509_crt_init(&g_caChain);
        int ret = mbedtls_x509_crt_parse_file(&g_caChain, CA_BUNDLE);
        // A positive result counts certificates that did not parse; the rest
        // are usable.  A negative one means nothing was read.
        g_caState = (ret >= 0 && g_caChain.version != 0) ? 1 : -1;
        if (g_caState > 0)
        {
            // Said once per run: the one line in a debug log that shows the
            // certificates are being checked, and against what.
            int roots = 0;
            for (const mbedtls_x509_crt *c = &g_caChain; c && c->version != 0; c = c->next)
                roots++;
            debugf("TLS: checking certificates against %d trusted roots\n", roots);
        }
        if (ret > 0)
            debugf("CA bundle: %d certificate(s) skipped\n", ret);
        if (g_caState < 0)
            debugf("CA bundle %s could not be loaded (mbedTLS -0x%04x)\n", CA_BUNDLE,
                   (unsigned)-ret);
    }
    return g_caState > 0 ? &g_caChain : NULL;
}

// What one handle's TLS connections check, and what the last one saw.  The
// verify callback writes it during a handshake, on the worker thread like
// every libcurl call, and printCertificateHelp() reads it afterwards.
struct TlsCheckState
{
    TlsTrust trust;
    // The host of the last URL set, for a certificate made out to an IP.
    std::string host;
    // CACert= parsed, once per handle: 0 not tried, 1 loaded, -1 failed.
    mbedtls_x509_crt ownCa;
    int ownCaState;
    // SHA-256 of the public key the server presented in the last handshake,
    // raw; empty before one.  What a PinnedKey= line would hold.
    std::string presentedKey;
    // Flags of the chain above the server's certificate, held back until
    // the callback reaches the certificate itself (always last) and knows
    // whether the pinned key makes them irrelevant.
    uint32_t chainFlags;
    // The last handshake failed because the key was not a pinned one.
    bool keyRefused;

    TlsCheckState() : ownCaState(0), chainFlags(0), keyRefused(false)
    {
        mbedtls_x509_crt_init(&ownCa);
    }
    ~TlsCheckState() { mbedtls_x509_crt_free(&ownCa); }
};

static const mbedtls_x509_crt *ownCaChain(TlsCheckState *st)
{
    if (st->ownCaState == 0)
    {
        st->ownCaState = 1;
        for (auto &der : st->trust.caCerts)
        {
            int ret = mbedtls_x509_crt_parse_der(&st->ownCa, (const unsigned char *)der.data(),
                                                 der.size());
            if (ret != 0)
            {
                debugf("CACert=: a certificate did not parse (mbedTLS -0x%04x)\n",
                       (unsigned)-ret);
                st->ownCaState = -1;
                break;
            }
        }
        if (st->ownCaState > 0)
            debugf("TLS: checking certificates against %u CA(s) from CACert=\n",
                   (unsigned)st->trust.caCerts.size());
    }
    return st->ownCaState > 0 ? &st->ownCa : NULL;
}

// mbedTLS calls this for each certificate of the chain it built, from the
// top down to the server's own (depth 0), with the problems found in it.
// Clearing them accepts the certificate; any left set fail the handshake
// (libcurl sets MBEDTLS_SSL_VERIFY_REQUIRED), as curl 60.  This replaces
// libcurl's own callback, which only clears the flags of a disabled check:
// it is installed only while checking is on (_applyDefaults()).
static int _verifyCertificate(void *userdata, mbedtls_x509_crt *crt, int depth, uint32_t *flags)
{
    TlsCheckState *st = (TlsCheckState *)userdata;
    bool pinned = !st->trust.pinnedKeys.empty();
    if (depth > 0)
    {
        if (pinned)
        {
            st->chainFlags |= *flags;
            *flags = 0;
        }
        return 0;
    }

    unsigned char key[32], cert[32];
    mbedtls_sha256(crt->pk_raw.p, crt->pk_raw.len, key, 0);
    mbedtls_sha256(crt->raw.p, crt->raw.len, cert, 0);
    st->presentedKey.assign((const char *)key, sizeof(key));
    // A home CA's certificate for a server reached by its address lists the
    // address as an iPAddress, which mbedTLS 2.28 never compared (3.6 does;
    // this stays as a fallback): without it CACert= could not work for a NAS
    // at 192.168.x.x.  Only with CACert=, so the public roots are checked
    // exactly as before.
    if (!pinned && !st->trust.caCerts.empty() && (*flags & MBEDTLS_X509_BADCERT_CN_MISMATCH) &&
        certificateListsIp(std::string((const char *)crt->raw.p, crt->raw.len), st->host))
    {
        debugf("TLS: the certificate names %s by address\n", st->host.c_str());
        *flags &= ~MBEDTLS_X509_BADCERT_CN_MISMATCH;
    }
    if (pinned)
    {
        // Either hash: a browser shows the certificate's more readily, and
        // pinning the key is what survives a renewal.
        std::string certHash((const char *)cert, sizeof(cert));
        bool match = false;
        for (auto &pin : st->trust.pinnedKeys)
            match = match || pin == st->presentedKey || pin == certHash;
        if (match)
        {
            // Self-signed, an unknown issuer, a name other than the host,
            // even expired: none of it matters for a key named outright.
            debugf("TLS: the server's key is the pinned one\n");
            *flags = 0;
        }
        else
        {
            *flags |= st->chainFlags | MBEDTLS_X509_BADCERT_OTHER;
            st->keyRefused = true;
        }
    }
    if (*flags && debugEnabled())
    {
        char why[512];
        if (mbedtls_x509_crt_verify_info(why, sizeof(why), "  ", *flags) > 0)
            debugf("TLS: certificate refused%s:\n%s",
                   st->keyRefused ? " (not the pinned key)" : "", why);
    }
    return 0;
}

// Runs for every new TLS connection, after libcurl has set mbedTLS up and
// before the handshake: the place to give it the trusted roots, and the
// callback that knows about PinnedKey=.
static CURLcode _sslContext(CURL *handle, void *sslConfig, void *userdata)
{
    (void)handle;
    TlsCheckState *st = (TlsCheckState *)userdata;
    st->presentedKey.clear();
    st->chainFlags = 0;
    st->keyRefused = false;
    const mbedtls_x509_crt *ca = st->trust.caCerts.empty() ? caChain() : ownCaChain(st);
    if (!ca)
        return CURLE_SSL_CACERT_BADFILE;
    mbedtls_ssl_config *conf = (mbedtls_ssl_config *)sslConfig;
    mbedtls_ssl_conf_ca_chain(conf, const_cast<mbedtls_x509_crt *>(ca), NULL);
    mbedtls_ssl_conf_verify(conf, _verifyCertificate, st);
    return CURLE_OK;
}

// VerifyTLS=false: see _applyDefaults().
static CURLcode _sslNoVerify(CURL *handle, void *sslConfig, void *userdata)
{
    (void)handle;
    (void)userdata;
    mbedtls_ssl_conf_authmode((mbedtls_ssl_config *)sslConfig, MBEDTLS_SSL_VERIFY_NONE);
    return CURLE_OK;
}

bool Curl::isCertificateError(int curlCode)
{
    return curlCode == CURLE_PEER_FAILED_VERIFICATION || curlCode == CURLE_SSL_CACERT_BADFILE;
}

bool Curl::wasCancelled(int curlCode)
{
    return curlCode == CURLE_ABORTED_BY_CALLBACK;
}

bool Curl::tlsVersionRefused(int curlCode) const
{
    // MBEDTLS_ERR_SSL_BAD_PROTOCOL_VERSION, as mbedtls_strerror() words it
    // and libcurl's mbedTLS backend copies it into the error buffer: the
    // code as well as the words.  mbedTLS 3.6 offers 1.2 and 1.3 in the
    // supported_versions extension, and a server without either (OpenSSL
    // with only 1.0, or only 1.2 against MinTLS=1.3) answers with an alert
    // instead: MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE.  mbedTLS does not say
    // which alert, but one during the handshake is never a network hiccup
    // worth three attempts; the help names the likely cause.
    return curlCode == CURLE_SSL_CONNECT_ERROR &&
           (strstr(_errorBuffer, "-0x6E80") != NULL ||
            strstr(_errorBuffer, "not within min/max boundaries") != NULL ||
            strstr(_errorBuffer, "-0x7780") != NULL ||
            strstr(_errorBuffer, "fatal alert message was received") != NULL);
}

bool Curl::redirectRefused(int curlCode, std::string &to) const
{
    // libcurl tries the redirect, refuses its protocol and keeps the 3xx
    // that asked for it; CURLINFO_REDIRECT_URL is empty by then.
    if (curlCode != CURLE_UNSUPPORTED_PROTOCOL)
        return false;
    long status = getStatusCode();
    if (status < 300 || status >= 400)
        return false;
    // The refused target is the last hop's Location (getResponseHeader()).
    std::string location = getResponseHeader("Location");
    if (location.empty())
        return false;
    to = urlWithoutCredentials(location);
    return true;
}

void Curl::printRedirectRefused(const std::string &remoteName, const std::string &to)
{
    printf(CONSOLE_RED "  FATAL: %s redirects to an" CONSOLE_RESET "\n", remoteName.c_str());
    printf(CONSOLE_RED "  address that is not https:" CONSOLE_RESET "\n");
    printf("    %s\n", printableName(to).c_str());
    printf("  Not followed: it would not be encrypted.\n");
    printf("  Use the server's https address.\n");
}

void Curl::printTooManyRedirects(const std::string &remoteName)
{
    printf(CONSOLE_RED "  FATAL: %s redirects more than" CONSOLE_RESET "\n", remoteName.c_str());
    printf(CONSOLE_RED "  5 times, most likely in a loop." CONSOLE_RESET "\n");
    printf("  Check the address in 3DSync.ini.\n");
}

bool Curl::isConnectionError(int curlCode)
{
    switch (curlCode)
    {
    case CURLE_COULDNT_RESOLVE_PROXY:
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_CONNECT:
    case CURLE_FTP_ACCEPT_TIMEOUT:
    case CURLE_FTP_CANT_GET_HOST:
    case CURLE_PARTIAL_FILE:
    case CURLE_OPERATION_TIMEDOUT:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_GOT_NOTHING:
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
        return true;
    default:
        return false;
    }
}

void Curl::printCertificateHelp(const char *remoteName, int curlCode, bool canOptOut) const
{
    if (curlCode == CURLE_SSL_CACERT_BADFILE)
    {
        if (!_tls->trust.caCerts.empty())
        {
            printf(CONSOLE_RED "%s: CACert= could not be read,\n" CONSOLE_RESET, remoteName);
            printf(CONSOLE_RED "  so 3DSync did not connect.\n" CONSOLE_RESET);
            printf("  Choose the CA's file again in the\n");
            printf("  configurator; it writes the line.\n");
            return;
        }
        printf(CONSOLE_RED "%s: the list of trusted certificates\n" CONSOLE_RESET, remoteName);
        printf(CONSOLE_RED "  is missing, so 3DSync did not connect.\n" CONSOLE_RESET);
        printf("  Reinstall 3DSync.\n");
        return;
    }
    printf(CONSOLE_RED "%s: the server's certificate could not\n" CONSOLE_RESET, remoteName);
    printf(CONSOLE_RED "  be verified, so 3DSync did not connect.\n" CONSOLE_RESET);
    if (_tls->keyRefused)
        printf("  Its key is not the one PinnedKey= names.\n");
    else
    {
        // A clock that was never set (2000, 2011) makes every certificate
        // look not yet valid: the most likely cause on a 3DS, and easy to fix.
        time_t now = time(NULL);
        struct tm *t = gmtime(&now);
        if (t)
            printf("  The 3DS date is %04d-%02d-%02d; if that is\n  wrong, set it in System Settings.\n",
                   t->tm_year + 1900, t->tm_mon + 1, t->tm_mday);
    }
    if (!canOptOut)
        return;
    if (_tls->presentedKey.empty())
    {
        // Refused before a certificate was seen; nothing to offer to pin.
        printf("  A server with its own certificate (a\n");
        printf("  NAS)? See \"Server certificates\" in\n");
        printf("  the README.\n");
        return;
    }
    if (_tls->keyRefused)
    {
        printf("  If its key changed on purpose, replace\n");
        printf("  the line in its section with:\n");
    }
    else
    {
        printf("  A server with its own certificate (a\n");
        printf("  NAS)? To trust its key, add this line\n");
        printf("  to its section, all on one line:\n");
    }
    // Copied from the saved log, which keeps it: one digit wrong and the
    // next sync refuses the server again, with the same message.
    printf("  PinnedKey=\n");
    for (auto &line : fingerprintLines(_tls->presentedKey))
        printf("  %s\n", line.c_str());
}

// The most a response kept in memory may hold; see _write_callback().
static const size_t MAX_RESPONSE_BYTES = 4u << 20;

// How long a transfer may go without receiving a byte; see _applyDefaults().
static const long STALL_SECONDS = 60;

Curl::Curl()
    : _downloadFile(nullptr), _downloaded(0), _bodyFromFile(false), _tls(new TlsCheckState()),
      _optionRefused(false)
{
    _errorBuffer[0] = '\0';
    // libcurl seeds one random generator for all TLS connections here, from
    // the 3DS's (sslcGenerateRandomData()).  If that fails, no handle: a
    // generator that was never seeded must not make TLS keys.  libcurl 8.24
    // ran its TLS setup only once even when it failed, and then let the next
    // init through (docker/curl-3ds.patch makes the failure stick); the result
    // is kept here as well, so it does not depend on that alone.
    static int globalInit = -1; // -1 not yet, then the CURLcode
    if (globalInit < 0)
        globalInit = curl_global_init(CURL_GLOBAL_ALL);
    if (globalInit != CURLE_OK)
    {
        _curl = NULL;
        printf(CONSOLE_RED "  Network setup failed: the 3DS's" CONSOLE_RESET "\n");
        printf(CONSOLE_RED "  secure random source is unavailable." CONSOLE_RESET "\n");
        printf("  Restart the console and try again.\n");
        return;
    }
    _curl = curl_easy_init();
    if (!_curl)
    {
        printf("Failed to init libcurl.\n");
        return; // every setopt below would be a null dereference
    }
    _applyDefaults();
}

void Curl::_applyDefaults()
{
    curl_easy_setopt(_curl, CURLOPT_USERAGENT, "3DSync/" APP_VERSION);
    curl_easy_setopt(_curl, CURLOPT_CONNECTTIMEOUT, 50L);
    // A transfer that stops receiving gives up instead of waiting for ever.
    // Wi-Fi dropping mid-file (the lid closed on a normal sync, a phone's FTP
    // app put to sleep) sends no error: the connection just goes quiet.  After
    // STALL_SECONDS without a byte it fails with CURLE_OPERATION_TIMEDOUT,
    // which every provider retries on a fresh connection.
    curl_easy_setopt(_curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(_curl, CURLOPT_LOW_SPEED_TIME, STALL_SECONDS);
    // Bigger pieces through the write and read callbacks, so a file meets
    // the SD card (and its TRANSFER_BUFFER, see fsutil.h) in fewer, larger
    // writes; libcurl's default is 16 KiB each way.  The socket buffers are
    // left alone on purpose: measured on hardware (SpeedyFTP, a 3DS FTP
    // server), SO_RCVBUF/SO_SNDBUF of 64 KiB or more drop uploads from about
    // 2.5 MB/s to under 100 KiB/s.
    curl_easy_setopt(_curl, CURLOPT_BUFFERSIZE, 64L * 1024);
    curl_easy_setopt(_curl, CURLOPT_UPLOAD_BUFFERSIZE, 64L * 1024);
    curl_easy_setopt(_curl, CURLOPT_FOLLOWLOCATION, 1L);
    // Which protocols a redirect may go to: see setURL().  A handful of hops
    // at most; no server 3DSync talks to needs more.
    curl_easy_setopt(_curl, CURLOPT_MAXREDIRS, 5L);
    _applyRedirectProtocols();
    // TLS 1.2 at least, or 1.3 where MinTLS=1.3 asks for it (WebDAV, FTP).
    // mbedTLS 3.6 has nothing older.  Mapped exactly: any value but 13, a
    // TlsTrust built some other way included, means 1.2.
    long sslVersion = _tls->trust.minTls == 13 ? CURL_SSLVERSION_TLSv1_3 : CURL_SSLVERSION_TLSv1_2;
    // A libcurl that refuses the option would fall back to its own minimum:
    // perform() then refuses to send anything.
    _optionRefused = curl_easy_setopt(_curl, CURLOPT_SSLVERSION, sslVersion) != CURLE_OK;
    if (_optionRefused)
        debugf("TLS: CURLOPT_SSLVERSION refused; no request will be sent\n");
    curl_easy_setopt(_curl, CURLOPT_ERRORBUFFER, _errorBuffer);
    // Not for a progress display: the callback is how START stops a file
    // transfer part way instead of after the whole file.
    curl_easy_setopt(_curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(_curl, CURLOPT_XFERINFOFUNCTION, _progress_callback);
    curl_easy_setopt(_curl, CURLOPT_XFERINFODATA, this);
    if (_tls->trust.verify)
    {
        curl_easy_setopt(_curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(_curl, CURLOPT_SSL_VERIFYHOST, 2L);
        // devkitPro's libcurl defaults to sdmc:/config/ssl/cacert.pem, which
        // few SD cards have: without this every connection would try to load
        // it, and fail.  The bundle comes from the callback below instead.
        curl_easy_setopt(_curl, CURLOPT_CAINFO, (char *)NULL);
        curl_easy_setopt(_curl, CURLOPT_CAPATH, (char *)NULL);
        // A libcurl without SSL_CTX_FUNCTION for its TLS backend refuses the
        // option; it then reads the bundle itself, once per connection.
        if (curl_easy_setopt(_curl, CURLOPT_SSL_CTX_FUNCTION, _sslContext) == CURLE_OK)
            curl_easy_setopt(_curl, CURLOPT_SSL_CTX_DATA, _tls);
        else
        {
            // Then PinnedKey= and CACert= cannot work either: such a server
            // is checked against the public roots, and most likely refused.
            debugf("TLS: no SSL_CTX_FUNCTION, using %s as it is\n", CA_BUNDLE);
            curl_easy_setopt(_curl, CURLOPT_CAINFO, CA_BUNDLE);
        }
    }
    else
    {
        curl_easy_setopt(_curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(_curl, CURLOPT_SSL_VERIFYHOST, 0L);
        // libcurl 8.24 verifies with MBEDTLS_SSL_VERIFY_REQUIRED even then and
        // clears only the flags its callback knows; mbedTLS's own key-usage
        // checks would still refuse a NAS's self-made certificate.
        // VerifyTLS=false means no check: as with libcurl 8.4.
        if (curl_easy_setopt(_curl, CURLOPT_SSL_CTX_FUNCTION, _sslNoVerify) != CURLE_OK)
            curl_easy_setopt(_curl, CURLOPT_SSL_CTX_FUNCTION, (void *)NULL);
        curl_easy_setopt(_curl, CURLOPT_SSL_CTX_DATA, (void *)NULL);
    }
    curl_easy_setopt(_curl, CURLOPT_PIPEWAIT, 1L);
    curl_easy_setopt(_curl, CURLOPT_WRITEFUNCTION, _write_callback);
    curl_easy_setopt(_curl, CURLOPT_WRITEDATA, this);
    curl_easy_setopt(_curl, CURLOPT_HEADERFUNCTION, _header_callback);
    curl_easy_setopt(_curl, CURLOPT_HEADERDATA, this);
    // Re-applied after every reset(), so no connection is opened without it.
    curl_easy_setopt(_curl, CURLOPT_CLOSESOCKETFUNCTION, _closeGracefully);

    // Options are re-applied after every reset(), so a run started in debug
    // mode traces every request without the handle having to be rebuilt.
    if (debugEnabled())
    {
        curl_easy_setopt(_curl, CURLOPT_VERBOSE, 1L);
        curl_easy_setopt(_curl, CURLOPT_DEBUGFUNCTION, _trace_callback);
        curl_easy_setopt(_curl, CURLOPT_DEBUGDATA, this);
    }
}

Curl::~Curl()
{
    curl_easy_cleanup(_curl);
    delete _tls;
}

void Curl::setTrust(const TlsTrust &trust)
{
    // A chain parsed for the previous CACert= must not outlive it.
    mbedtls_x509_crt_free(&_tls->ownCa);
    mbedtls_x509_crt_init(&_tls->ownCa);
    _tls->ownCaState = 0;
    _tls->trust = trust;
    if (_curl)
        _applyDefaults();
}

// A redirect keeps the protocol of the request, or goes from http to https:
// an https request is never sent on to plain http (or ftp, file, ...), where
// the request and its body would cross the network in the clear.  libcurl's
// own default allows http, https, ftp and ftps from any of them.
void Curl::_applyRedirectProtocols()
{
    bool https = strncasecmp(_lastUrl.c_str(), "https://", 8) == 0;
    if (curl_easy_setopt(_curl, CURLOPT_REDIR_PROTOCOLS_STR, https ? "https" : "http,https") !=
        CURLE_OK)
    {
        // Then no redirect is followed at all, rather than libcurl's default
        // of http, https, ftp and ftps from anywhere.
        debugf("CURLOPT_REDIR_PROTOCOLS_STR refused; redirects are not followed\n");
        curl_easy_setopt(_curl, CURLOPT_FOLLOWLOCATION, 0L);
    }
}

void Curl::setURL(std::string URL)
{
    _lastUrl = URL;
    _tls->host = urlHost(URL);
    curl_easy_setopt(_curl, CURLOPT_URL, URL.c_str());
    _applyRedirectProtocols();
}

std::string Curl::getURL() const
{
    return _lastUrl;
}

void Curl::setHeaders(curl_slist *headers)
{
    curl_easy_setopt(_curl, CURLOPT_HTTPHEADER, headers);
}

void Curl::setReadData(void *pointer, curl_off_t size)
{
    curl_easy_setopt(_curl, CURLOPT_READFUNCTION, _read_callback);
    curl_easy_setopt(_curl, CURLOPT_READDATA, pointer);
    curl_easy_setopt(_curl, CURLOPT_SEEKFUNCTION, _seek_callback);
    curl_easy_setopt(_curl, CURLOPT_SEEKDATA, pointer);
    curl_easy_setopt(_curl, CURLOPT_POSTFIELDS, NULL);
    curl_easy_setopt(_curl, CURLOPT_POST, 1L);
    curl_easy_setopt(_curl, CURLOPT_POSTFIELDSIZE_LARGE, size);
    _bodyFromFile = true;
}

void Curl::setPostData(const std::string &data)
{
    _postData = data;
    _bodyFromFile = false;
    curl_easy_setopt(_curl, CURLOPT_POSTFIELDS, _postData.data());
    curl_easy_setopt(_curl, CURLOPT_POSTFIELDSIZE, _postData.size());
    curl_easy_setopt(_curl, CURLOPT_POST, 1L);
}

void Curl::resetToGet()
{
    _postData.clear();
    _bodyFromFile = false;
    curl_easy_setopt(_curl, CURLOPT_HTTPGET, 1L);
    // No stale FILE* behind a body streamed earlier (setReadData()).
    curl_easy_setopt(_curl, CURLOPT_READDATA, NULL);
    curl_easy_setopt(_curl, CURLOPT_SEEKDATA, NULL);
}

int Curl::perform()
{
    _responseData.clear();
    _rawHeaders.clear();
    _responseTooLarge = false;
    // A retry must not append to what the previous attempt left in the file;
    // FTP's retry loop never rewound it, and appended.
    rewindDownloadFile();

    if (!_curl)
    {
        printf("Network error: libcurl was not initialised.\n");
        return CURLE_FAILED_INIT;
    }

    _errorBuffer[0] = '\0';
    if (_optionRefused)
        return CURLE_NOT_BUILT_IN; // see _applyDefaults(): not below TLS 1.2
    CURLcode rescode = curl_easy_perform(_curl);
    long status = getStatusCode();
    // mbedTLS checks the certificate's key usage, extended key usage and (TLS
    // 1.2) curve after the verify callback; a failure there ends the
    // handshake as MBEDTLS_ERR_SSL_BAD_CERTIFICATE, which libcurl reports as
    // a connect error (35).  It is a certificate problem: never retried, and
    // explained as one (isCertificateError()).
    if (rescode == CURLE_SSL_CONNECT_ERROR && strstr(_errorBuffer, "-0x7A00") != NULL)
        rescode = CURLE_PEER_FAILED_VERIFICATION;

    // No printf here: the caller decides what a failure means.  A refused
    // FTP CWD is "nothing there yet" while listing, and announcing it as a
    // network error would contradict the provider.  Every _performWithRetry()
    // prints the reason itself; the code is in the debug output below.

    if (debugEnabled())
    {
        double seconds = 0;
        curl_easy_getinfo(_curl, CURLINFO_TOTAL_TIME, &seconds);
        debugf("status %ld, %d bytes, %d ms  <-  %s\n", status,
               (int)_responseData.size(), (int)(seconds * 1000),
               _lastUrl.c_str());

        // A file's throughput, to compare SD card and Wi-Fi speed on hardware:
        // the line above counts only what was kept in memory.
        curl_off_t down = 0, up = 0;
        curl_easy_getinfo(_curl, CURLINFO_SIZE_DOWNLOAD_T, &down);
        curl_easy_getinfo(_curl, CURLINFO_SIZE_UPLOAD_T, &up);
        if (down + up >= 256 * 1024 && seconds > 0)
            debugf("  %lld KiB down, %lld KiB up, %d KiB/s\n",
                   (long long)(down / 1024), (long long)(up / 1024),
                   (int)((down + up) / 1024 / seconds));

        if (rescode != CURLE_OK)
        {
            // The transport failure is the one error worth spelling out twice:
            // the code above is what a bug report needs, and the OS errno says
            // whether the console got as far as a socket.
            debugf("curl error %d (%s)\n", (int)rescode, curl_easy_strerror(rescode));
            long oserrno = 0;
            if (curl_easy_getinfo(_curl, CURLINFO_OS_ERRNO, &oserrno) == CURLE_OK &&
                oserrno != 0)
                debugf("  socket errno %ld: %s\n", oserrno, strerror((int)oserrno));
        }

        // A non-2xx body is the remote explaining itself, and the callers that
        // only look at the status code throw it away.  Status 0 with no error
        // is a protocol that reports none (an FTP listing), not a failure —
        // dumping there would print the listing itself.
        if (rescode != CURLE_OK || status >= 300 || (status != 0 && status < 200))
        {
            if (_downloadFile != nullptr)
                debugf("  body went to the download file\n");
            else
                debugBody("  response", _responseData);
        }
    }
    return rescode;
}

std::string Curl::getResponse() const
{
    return _responseData;
}

long Curl::getStatusCode() const
{
    long code = 0;
    curl_easy_getinfo(_curl, CURLINFO_RESPONSE_CODE, &code);
    return code;
}

long Curl::getAuthOffered() const
{
    // Collected from every WWW-Authenticate of the transfer and cleared only
    // when the next one starts, so it still holds the 401's answer after the
    // retried request has succeeded.
    long methods = 0;
    curl_easy_getinfo(_curl, CURLINFO_HTTPAUTH_AVAIL, &methods);
    return methods;
}

std::string Curl::getResponseHeader(const std::string &name) const
{
    // _rawHeaders holds every hop's headers, redirects included: only the
    // last block is the answer, and a header is a whole line's name, so
    // neither a redirect's Location nor Content-Location, nor a value that
    // happens to contain "location:", passes for it.
    size_t block = 0;
    for (size_t pos = 0; (pos = _rawHeaders.find("HTTP/", pos)) != std::string::npos; pos += 5)
        if (pos == 0 || _rawHeaders[pos - 1] == '\n')
            block = pos;
    std::string prefix = name + ":";
    for (size_t line = block; line < _rawHeaders.size();)
    {
        size_t end = _rawHeaders.find('\n', line);
        if (end == std::string::npos)
            end = _rawHeaders.size();
        if (end - line >= prefix.size() &&
            strncasecmp(_rawHeaders.c_str() + line, prefix.c_str(), prefix.size()) == 0)
        {
            std::string value = _rawHeaders.substr(line + prefix.size(), end - line - prefix.size());
            while (!value.empty() && (value[0] == ' ' || value[0] == '\t'))
                value.erase(0, 1);
            while (!value.empty() && (value[value.size() - 1] == '\r' ||
                                      value[value.size() - 1] == ' '))
                value.erase(value.size() - 1);
            return value;
        }
        line = end + 1;
    }
    return "";
}

void Curl::setDownloadFile(FILE *fp)
{
    _downloadFile = fp;
}

void Curl::clearDownloadFile()
{
    _downloadFile = nullptr;
}

void Curl::rewindDownloadFile()
{
    if (_downloadFile)
    {
        rewind(_downloadFile);
        ftruncate(fileno(_downloadFile), 0);
    }
    _downloaded = 0;
}

std::string Curl::downloadedBody(size_t max) const
{
    std::string body;
    if (!_downloadFile)
        return body;
    fflush(_downloadFile);
    long end = ftell(_downloadFile);
    if (end <= 0 || fseek(_downloadFile, 0, SEEK_SET) != 0)
        return body;
    body.resize(std::min((size_t)end, max));
    body.resize(fread(&body[0], 1, body.size(), _downloadFile));
    fseek(_downloadFile, end, SEEK_SET);
    return body;
}

void Curl::setPatch()
{
    curl_easy_setopt(_curl, CURLOPT_CUSTOMREQUEST, "PATCH");
}

void Curl::clearCustomRequest()
{
    curl_easy_setopt(_curl, CURLOPT_CUSTOMREQUEST, NULL);
}

void Curl::reset()
{
    curl_easy_reset(_curl);
    _postData.clear();
    _downloadFile = nullptr;
    _bodyFromFile = false;
    _applyDefaults();
}

void Curl::setUserPassword(const std::string &user, const std::string &password,
                           long methods)
{
    _userPassword = user + ":" + password;
    curl_easy_setopt(_curl, CURLOPT_USERPWD, _userPassword.c_str());
    curl_easy_setopt(_curl, CURLOPT_HTTPAUTH, methods);
}

void Curl::setBearerToken(const std::string &token)
{
    _bearer = token;
    curl_easy_setopt(_curl, CURLOPT_XOAUTH2_BEARER, _bearer.empty() ? (const char *)NULL : _bearer.c_str());
    curl_easy_setopt(_curl, CURLOPT_HTTPAUTH, _bearer.empty() ? CURLAUTH_NONE : CURLAUTH_BEARER);
}

void Curl::setCustomRequest(const char *method)
{
    curl_easy_setopt(_curl, CURLOPT_CUSTOMREQUEST, method);
}

void Curl::setNoBody(bool enabled)
{
    curl_easy_setopt(_curl, CURLOPT_NOBODY, enabled ? 1L : 0L);
}

void Curl::setFileTime(bool enabled)
{
    curl_easy_setopt(_curl, CURLOPT_FILETIME, enabled ? 1L : 0L);
}

void Curl::setUploadFile(FILE *fp, curl_off_t size)
{
    curl_easy_setopt(_curl, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(_curl, CURLOPT_READFUNCTION, _read_callback);
    curl_easy_setopt(_curl, CURLOPT_READDATA, fp);
    // CURLAUTH_ANY sends the first request without credentials to learn the
    // scheme, so the body goes out once, gets a 401, and has to be sent
    // again.  Without a way to rewind it libcurl gives up with "Send failed
    // since rewinding of the data stream failed" (curl 65) — on every WebDAV
    // PUT, until a retry with the scheme already known got through.
    curl_easy_setopt(_curl, CURLOPT_SEEKFUNCTION, _seek_callback);
    curl_easy_setopt(_curl, CURLOPT_SEEKDATA, fp);
    curl_easy_setopt(_curl, CURLOPT_INFILESIZE_LARGE, size);
    _bodyFromFile = true;
}

void Curl::setUseSSL(long level)
{
    curl_easy_setopt(_curl, CURLOPT_USE_SSL, level);
}

void Curl::setFreshConnect(bool enabled)
{
    curl_easy_setopt(_curl, CURLOPT_FRESH_CONNECT, enabled ? 1L : 0L);
}

void Curl::setDirListOnly(bool enabled)
{
    curl_easy_setopt(_curl, CURLOPT_DIRLISTONLY, enabled ? 1L : 0L);
}

void Curl::setCreateMissingDirs(bool enabled)
{
    curl_easy_setopt(_curl, CURLOPT_FTP_CREATE_MISSING_DIRS,
                     enabled ? (long)CURLFTP_CREATE_DIR_RETRY : (long)CURLFTP_CREATE_DIR_NONE);
}

void Curl::setActiveMode(bool enabled)
{
    // "-" makes libcurl listen on its own address instead of issuing PASV.
    curl_easy_setopt(_curl, CURLOPT_FTPPORT, enabled ? "-" : NULL);
}

void Curl::setPostQuote(curl_slist *commands)
{
    curl_easy_setopt(_curl, CURLOPT_POSTQUOTE, commands);
}

void Curl::setWildcardMatch(ChunkBeginFn fn, void *userdata)
{
    curl_easy_setopt(_curl, CURLOPT_WILDCARDMATCH, fn ? 1L : 0L);
    curl_easy_setopt(_curl, CURLOPT_CHUNK_BGN_FUNCTION, fn);
    curl_easy_setopt(_curl, CURLOPT_CHUNK_DATA, userdata);
}

long Curl::getFileTime() const
{
    long filetime = -1;
    curl_easy_getinfo(_curl, CURLINFO_FILETIME, &filetime);
    return filetime;
}

curl_off_t Curl::getContentLength() const
{
    curl_off_t length = -1;
    curl_easy_getinfo(_curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length);
    return length;
}

size_t Curl::_read_callback(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    FILE *readhere = (FILE *)userdata;
    if (readhere == NULL)
        return CURL_READFUNC_ABORT; // resetToGet() let go of the file
    size_t read = fread(ptr, size, nmemb, readhere);
    // A short read is normal at the end of the file; an error is not, and
    // libcurl can only report it as a vague "read function failure".
    if (read < nmemb && ferror(readhere))
        debugf("upload: reading the local file failed: %s\n", strerror(errno));
    return read;
}

int Curl::_seek_callback(void *userdata, curl_off_t offset, int origin)
{
    FILE *fp = (FILE *)userdata;
    if (fp == NULL || fseek(fp, (long)offset, origin) != 0)
    {
        debugf("upload: cannot rewind the local file: %s\n", fp ? strerror(errno) : "none");
        return CURL_SEEKFUNC_CANTSEEK;
    }
    return CURL_SEEKFUNC_OK;
}

size_t Curl::_write_callback(void *data, size_t size, size_t nmemb, void *userdata)
{
    Curl *self = static_cast<Curl *>(userdata);
    size_t totalSize = size * nmemb;
    if (self->_downloadFile != nullptr)
    {
        size_t written = fwrite(data, size, nmemb, self->_downloadFile);
        self->_downloaded += (long long)(written * size);
        // Returning less than asked aborts the transfer with CURLE_WRITE_ERROR,
        // which says nothing about the SD card being full or write-protected.
        if (written < nmemb)
            debugf("download: writing to the SD card failed after %d of %d "
                   "bytes: %s\n", (int)(written * size), (int)totalSize,
                   strerror(errno));
        return written;
    }
    // What is kept in memory is a listing page, a token or an error body:
    // a Drive or Dropbox page is ~1 MB at most, and a WebDAV Depth: infinity
    // listing past this falls back to Depth 1 (see _propfind()).  Parsing
    // copies the body a few times, so this is kept well below the heap; and
    // a hostile or broken server streaming without end would otherwise take
    // the 3DS's memory with it.  Returning 0 ends the transfer with
    // CURLE_WRITE_ERROR, and responseTooLarge() keeps it from being retried.
    if (self->_responseData.size() + totalSize > MAX_RESPONSE_BYTES)
    {
        self->_responseTooLarge = true;
        printf("  Server response over %d MB: not read.\n",
               (int)(MAX_RESPONSE_BYTES >> 20));
        return 0;
    }
    self->_responseData.append(static_cast<char *>(data), totalSize);
    return totalSize;
}

int Curl::_progress_callback(void *userdata, curl_off_t dltotal, curl_off_t dlnow,
                             curl_off_t ultotal, curl_off_t ulnow)
{
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    // Only file transfers: a listing or a token refresh cut short would turn
    // a cancel into an error report for the remote.
    Curl *self = static_cast<Curl *>(userdata);
    return (self->_downloadFile != nullptr || self->_bodyFromFile) && transferCancelled();
}

size_t Curl::_header_callback(void *data, size_t size, size_t nmemb, void *userdata)
{
    Curl *self = static_cast<Curl *>(userdata);
    size_t totalSize = size * nmemb;
    self->_rawHeaders.append(static_cast<char *>(data), totalSize);
    return totalSize;
}

// ---------------------------------------------------------------------------
// _trace_callback  — libcurl's protocol trace, debug mode only
// ---------------------------------------------------------------------------
// Only the informational and header lines are shown: the payload would bury
// them, and a save file printed to the console is noise.  Header lines go
// through debugRedact() because the request ones carry the bearer token.
// ---------------------------------------------------------------------------
int Curl::_trace_callback(CURL *handle, curl_infotype type, char *data,
                          size_t size, void *userdata)
{
    (void)handle;
    (void)userdata;

    const char *prefix;
    switch (type)
    {
    case CURLINFO_TEXT:
        prefix = "*";
        break;
    case CURLINFO_HEADER_OUT:
        prefix = ">";
        break;
    case CURLINFO_HEADER_IN:
        prefix = "<";
        break;
    default:
        return 0; // DATA_IN / DATA_OUT / SSL_DATA_*
    }

    // One call can carry several lines, and every one wants its own prefix.
    std::string text = debugRedact(std::string(data, size));
    size_t start = 0;
    while (start < text.size())
    {
        size_t end = text.find('\n', start);
        std::string line = text.substr(start, (end == std::string::npos)
                                                  ? std::string::npos
                                                  : end - start);
        while (!line.empty() && (line[line.size() - 1] == '\r' ||
                                 line[line.size() - 1] == ' '))
            line.erase(line.size() - 1);
        // Server text (names in a listing, headers, replies): an ESC in it
        // would recolour the log.
        if (!line.empty())
            debugf("%s %s\n", prefix, printableName(line).c_str());
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return 0;
}

void Curl::printTlsVersionHelp(const std::string &remoteName) const
{
    printf(CONSOLE_RED "  FATAL: %s refused the TLS handshake," CONSOLE_RESET "\n",
           remoteName.c_str());
    printf(CONSOLE_RED "  or something on the network interferes." CONSOLE_RESET "\n");
    if (_tls->trust.minTls == 13)
    {
        printf("  It may not offer TLS 1.3: remove\n");
        printf("  MinTLS=1.3 from its section to allow 1.2.\n");
        return;
    }
    printf("  It probably offers only TLS 1.0 or 1.1,\n");
    printf("  which 3DSync cannot use (no longer safe):\n");
    printf("  the server needs an update.\n");
}
