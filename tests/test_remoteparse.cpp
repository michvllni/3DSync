// Each remote's own parsing, fed the responses a server really sends.  The
// payloads below are trimmed from the API documentation and from real server
// output, so a change in how a response is read shows up here rather than on
// hardware.

#include "framework.h"

#include "../source/modules/remoteparse.h"
#include "../source/utils/json.h"

// ---------------------------------------------------------------------------
// Dropbox list_folder
// ---------------------------------------------------------------------------

namespace
{
const char *DROPBOX_PAGE =
    "{\"entries\":["
    "{\".tag\":\"folder\",\"name\":\"saves\",\"path_lower\":\"/3ds/saves\","
    "\"path_display\":\"/3DS/saves\",\"id\":\"id:folder1\"},"
    "{\".tag\":\"file\",\"name\":\"001.sav\",\"path_lower\":\"/3ds/saves/game/001.sav\","
    "\"path_display\":\"/3DS/saves/Game/001.sav\",\"id\":\"id:file1\","
    "\"client_modified\":\"2024-05-28T14:32:00Z\",\"server_modified\":\"2024-05-28T14:32:01Z\","
    "\"rev\":\"5e1f2a3b4c\",\"size\":32768,\"is_downloadable\":true,"
    "\"content_hash\":\"deadbeef\"},"
    "{\".tag\":\"deleted\",\"name\":\"gone.sav\",\"path_lower\":\"/3ds/saves/gone.sav\","
    "\"path_display\":\"/3DS/saves/gone.sav\"}"
    "],\"cursor\":\"AAE\",\"has_more\":false}";
} // namespace

TEST(dropbox_parse, reads_a_file_entry)
{
    std::map<std::string, RemoteFileInfo> out;
    parseDropboxEntries(DROPBOX_PAGE, "/3DS/saves", out);

    CHECK_EQ(out.size(), (size_t)1); // the folder and the deleted entry are skipped
    CHECK_EQ(out.count("/Game/001.sav"), (size_t)1);
    CHECK_STR_EQ(out["/Game/001.sav"].tag, "deadbeef");
    // Addressing the revision pins the download to what was listed.
    CHECK_STR_EQ(out["/Game/001.sav"].id, "rev:5e1f2a3b4c");
    CHECK_STR_EQ(out["/Game/001.sav"].relPath, "/Game/001.sav");
}

TEST(dropbox_parse, matches_the_root_case_insensitively)
{
    // Dropbox paths are case-insensitive, so a folder stored as "/3DS" must
    // still match a root configured as "/3ds".
    std::map<std::string, RemoteFileInfo> out;
    parseDropboxEntries(DROPBOX_PAGE, "/3ds/saves", out);
    CHECK_EQ(out.count("/Game/001.sav"), (size_t)1);
}

TEST(dropbox_parse, ignores_entries_outside_the_root)
{
    std::map<std::string, RemoteFileInfo> out;
    parseDropboxEntries(DROPBOX_PAGE, "/Elsewhere", out);
    CHECK_EQ(out.size(), (size_t)0);
}

TEST(dropbox_parse, skips_in_flight_transfers)
{
    const char *page =
        "{\"entries\":["
        "{\".tag\":\"file\",\"path_display\":\"/3DS/001.sav.3dstmp\",\"rev\":\"a\","
        "\"content_hash\":\"h1\"},"
        "{\".tag\":\"file\",\"path_display\":\"/3DS/001.sav\",\"rev\":\"b\","
        "\"content_hash\":\"h2\"}]}";
    std::map<std::string, RemoteFileInfo> out;
    parseDropboxEntries(page, "/3DS", out);
    CHECK_EQ(out.size(), (size_t)1);
    CHECK_EQ(out.count("/001.sav"), (size_t)1);
}

TEST(dropbox_parse, falls_back_to_path_lower)
{
    const char *page = "{\"entries\":[{\".tag\":\"file\","
                       "\"path_lower\":\"/3ds/001.sav\",\"rev\":\"a\",\"content_hash\":\"h\"}]}";
    std::map<std::string, RemoteFileInfo> out;
    parseDropboxEntries(page, "/3ds", out);
    CHECK_EQ(out.count("/001.sav"), (size_t)1);
}

TEST(dropbox_parse, handles_unicode_and_braces_in_names)
{
    const char *page =
        "{\"entries\":[{\".tag\":\"file\","
        "\"path_display\":\"/3DS/Pok\\u00e9mon {X}/001.sav\",\"rev\":\"a\","
        "\"content_hash\":\"h\"}]}";
    std::map<std::string, RemoteFileInfo> out;
    parseDropboxEntries(page, "/3DS", out);
    CHECK_EQ(out.size(), (size_t)1);
    CHECK_EQ(out.count("/Pok\xc3\xa9mon {X}/001.sav"), (size_t)1);
}

TEST(dropbox_parse, an_entry_equal_to_the_root_is_not_a_child)
{
    const char *page = "{\"entries\":[{\".tag\":\"file\",\"path_display\":\"/3DS\","
                       "\"rev\":\"a\",\"content_hash\":\"h\"}]}";
    std::map<std::string, RemoteFileInfo> out;
    parseDropboxEntries(page, "/3DS", out);
    CHECK_EQ(out.size(), (size_t)0);
}

TEST(dropbox_parse, a_sibling_sharing_the_root_prefix_is_excluded)
{
    // "/3DSync" starts with "/3DS" but is not inside it.
    const char *page = "{\"entries\":[{\".tag\":\"file\","
                       "\"path_display\":\"/3DSync/001.sav\",\"rev\":\"a\",\"content_hash\":\"h\"}]}";
    std::map<std::string, RemoteFileInfo> out;
    parseDropboxEntries(page, "/3DS", out);
    CHECK_EQ(out.size(), (size_t)0);
}

TEST(dropbox_parse, pages_accumulate)
{
    // list_folder/continue returns the same shape; the caller merges into one map.
    std::map<std::string, RemoteFileInfo> out;
    parseDropboxEntries("{\"entries\":[{\".tag\":\"file\",\"path_display\":\"/r/a.sav\","
                        "\"rev\":\"1\",\"content_hash\":\"h1\"}],\"has_more\":true,"
                        "\"cursor\":\"C1\"}", "/r", out);
    parseDropboxEntries("{\"entries\":[{\".tag\":\"file\",\"path_display\":\"/r/b.sav\","
                        "\"rev\":\"2\",\"content_hash\":\"h2\"}],\"has_more\":false}", "/r", out);
    CHECK_EQ(out.size(), (size_t)2);
    CHECK_STR_EQ(out["/a.sav"].tag, "h1");
    CHECK_STR_EQ(out["/b.sav"].tag, "h2");
}

// ---------------------------------------------------------------------------
// WebDAV PROPFIND
// ---------------------------------------------------------------------------

namespace
{
const char *DAV_BODY =
    "<?xml version=\"1.0\"?>"
    "<d:multistatus xmlns:d=\"DAV:\">"
    "  <d:response>"
    "    <d:href>/dav/3DS/</d:href>"
    "    <d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype>"
    "      <d:getetag>\"root\"</d:getetag></d:prop>"
    "      <d:status>HTTP/1.1 200 OK</d:status></d:propstat>"
    "  </d:response>"
    "  <d:response>"
    "    <d:href>/dav/3DS/Game/</d:href>"
    "    <d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype>"
    "      <d:getetag>\"dir\"</d:getetag></d:prop></d:propstat>"
    "  </d:response>"
    "  <d:response>"
    "    <d:href>/dav/3DS/Game/001.sav</d:href>"
    "    <d:propstat><d:prop><d:resourcetype/>"
    "      <d:getetag>W/\"abc123\"</d:getetag>"
    "      <d:getcontentlength>32768</d:getcontentlength>"
    "      <d:getlastmodified>Tue, 28 May 2024 14:32:00 GMT</d:getlastmodified>"
    "    </d:prop></d:propstat>"
    "  </d:response>"
    "</d:multistatus>";
} // namespace

TEST(webdav_parse, reads_files_and_collections)
{
    std::vector<DavEntry> out;
    parseDavResponses(DAV_BODY, "/dav/3DS/", out);

    // The root's own entry is dropped; the folder and the file remain.
    CHECK_EQ(out.size(), (size_t)2);
    CHECK_STR_EQ(out[0].relPath, "/Game");
    CHECK(out[0].isCollection);
    CHECK_STR_EQ(out[1].relPath, "/Game/001.sav");
    CHECK(!out[1].isCollection);
}

TEST(webdav_parse, unescapes_xml_in_hrefs)
{
    // #61 S13: "A & B.sav" arrives as &amp;, and must match the local file.
    const char *body =
        "<multistatus><response><href>/dav/3DS/A%20&amp;%20B.sav</href><propstat><prop>"
        "<resourcetype/><getcontentlength>1</getcontentlength>"
        "</prop></propstat></response></multistatus>";
    std::vector<DavEntry> out;
    CHECK_EQ(parseDavResponses(body, "/dav/3DS/", out), 1);
    CHECK_EQ(out.size(), (size_t)1);
    CHECK_STR_EQ(out[0].relPath, "/A & B.sav");
}

TEST(webdav_parse, counts_the_root_as_matched)
{
    std::vector<DavEntry> out;
    CHECK_EQ(parseDavResponses(DAV_BODY, "/dav/3DS/", out), 3);
    // The root spelled without its slash still counts, and is not listed.
    const char *bare =
        "<multistatus><response><href>/dav/3DS</href><propstat><prop>"
        "<resourcetype><collection/></resourcetype></prop></propstat></response></multistatus>";
    std::vector<DavEntry> empty;
    CHECK_EQ(parseDavResponses(bare, "/dav/3DS/", empty), 1);
    CHECK(empty.empty());
}

TEST(webdav_parse, a_listing_under_another_root_matches_nothing)
{
    // #61 S12: a Url= with %20 compared against decoded hrefs matched nothing,
    // which looked like an empty folder; the provider now fails on 0.
    std::vector<DavEntry> out;
    std::string first;
    CHECK_EQ(parseDavResponses(DAV_BODY, "/dav/My%20Saves/", out, &first), 0);
    CHECK(out.empty());
    CHECK_STR_EQ(first, "/dav/3DS/"); // for the message
}

TEST(webdav_parse, reads_the_size_where_given)
{
    std::vector<DavEntry> out;
    parseDavResponses(DAV_BODY, "/dav/3DS/", out);
    CHECK_EQ(out[1].size, 32768LL);
    CHECK_EQ(out[0].size, -1LL); // a collection sends none

    const char *odd =
        "<multistatus><response><href>/dav/3DS/x.sav</href><propstat><prop>"
        "<resourcetype/><getcontentlength>12kB</getcontentlength>"
        "</prop></propstat></response></multistatus>";
    std::vector<DavEntry> unreadable;
    parseDavResponses(odd, "/dav/3DS/", unreadable);
    CHECK_EQ(unreadable.size(), (size_t)1);
    CHECK_EQ(unreadable[0].size, -1LL);
}

TEST(webdav_parse, prefers_the_etag_and_strips_its_quoting)
{
    std::vector<DavEntry> out;
    parseDavResponses(DAV_BODY, "/dav/3DS/", out);
    CHECK_STR_EQ(out[1].tag, "abc123");
}

TEST(webdav_parse, falls_back_to_size_and_last_modified)
{
    const char *body =
        "<multistatus><response><href>/dav/3DS/001.sav</href><propstat><prop>"
        "<resourcetype/>"
        "<getcontentlength>512</getcontentlength>"
        "<getlastmodified>Tue, 28 May 2024 14:32:00 GMT</getlastmodified>"
        "</prop></propstat></response></multistatus>";
    std::vector<DavEntry> out;
    parseDavResponses(body, "/dav/3DS/", out);
    CHECK_EQ(out.size(), (size_t)1);
    CHECK_STR_EQ(out[0].tag, "512:Tue, 28 May 2024 14:32:00 GMT");
}

TEST(webdav_parse, accepts_an_absolute_href)
{
    // Some servers answer with a full URL instead of a path.
    const char *body =
        "<multistatus><response>"
        "<href>https://nas.example/dav/3DS/001.sav</href>"
        "<propstat><prop><resourcetype/><getetag>\"e\"</getetag></prop></propstat>"
        "</response></multistatus>";
    std::vector<DavEntry> out;
    parseDavResponses(body, "/dav/3DS/", out);
    CHECK_EQ(out.size(), (size_t)1);
    CHECK_STR_EQ(out[0].relPath, "/001.sav");
}

TEST(webdav_parse, decodes_percent_escapes_in_hrefs)
{
    const char *body =
        "<multistatus><response>"
        "<href>/dav/3DS/Pok%C3%A9mon%20X/001.sav</href>"
        "<propstat><prop><resourcetype/><getetag>\"e\"</getetag></prop></propstat>"
        "</response></multistatus>";
    std::vector<DavEntry> out;
    parseDavResponses(body, "/dav/3DS/", out);
    CHECK_EQ(out.size(), (size_t)1);
    CHECK_STR_EQ(out[0].relPath, "/Pok\xc3\xa9mon X/001.sav");
}

TEST(webdav_parse, ignores_responses_outside_the_root)
{
    const char *body =
        "<multistatus><response>"
        "<href>/dav/other/001.sav</href>"
        "<propstat><prop><resourcetype/><getetag>\"e\"</getetag></prop></propstat>"
        "</response></multistatus>";
    std::vector<DavEntry> out;
    parseDavResponses(body, "/dav/3DS/", out);
    CHECK_EQ(out.size(), (size_t)0);
}

TEST(webdav_parse, a_collection_marker_belongs_to_its_own_response)
{
    // The file is listed first and must not inherit the folder's <collection/>.
    const char *body =
        "<multistatus>"
        "<response><href>/r/001.sav</href><propstat><prop><resourcetype/>"
        "<getetag>\"f\"</getetag></prop></propstat></response>"
        "<response><href>/r/dir/</href><propstat><prop>"
        "<resourcetype><collection/></resourcetype><getetag>\"d\"</getetag>"
        "</prop></propstat></response>"
        "</multistatus>";
    std::vector<DavEntry> out;
    parseDavResponses(body, "/r/", out);
    CHECK_EQ(out.size(), (size_t)2);
    CHECK_STR_EQ(out[0].relPath, "/001.sav");
    CHECK(!out[0].isCollection);
    CHECK(out[1].isCollection);
}

TEST(webdav_parse, empty_body_yields_nothing)
{
    std::vector<DavEntry> out;
    parseDavResponses("", "/r/", out);
    parseDavResponses("<multistatus></multistatus>", "/r/", out);
    CHECK_EQ(out.size(), (size_t)0);
}

// ---------------------------------------------------------------------------
// FTP URLs and size:time tags
// ---------------------------------------------------------------------------

TEST(ftp_parse, builds_urls)
{
    CHECK_STR_EQ(buildFtpUrl(false, "192.168.1.10", 21, "saves/001.sav"),
                 "ftp://192.168.1.10:21/saves/001.sav");
    CHECK_STR_EQ(buildFtpUrl(false, "nas.local", 2121, ""), "ftp://nas.local:2121/");
    // Implicit TLS is the scheme's job, not an option's.
    CHECK_STR_EQ(buildFtpUrl(true, "nas.local", 990, "x"), "ftps://nas.local:990/x");
}

TEST(ftp_parse, encodes_the_path_in_urls)
{
    CHECK_STR_EQ(buildFtpUrl(false, "h", 21, "My Games/Pok\xc3\xa9mon/001.sav"),
                 "ftp://h:21/My%20Games/Pok%C3%A9mon/001.sav");
    // '*' is encoded like any other reserved character, which is why the
    // listing wildcard is appended after the path is built rather than passed
    // through here — libcurl would match a literal "%2A" otherwise.
    CHECK_STR_EQ(buildFtpUrl(false, "h", 21, "dir/*"), "ftp://h:21/dir/%2A");
    CHECK_STR_EQ(buildFtpUrl(false, "h", 21, "dir") + "/*", "ftp://h:21/dir/*");
}

TEST(remote_tags, size_and_time_format)
{
    CHECK_STR_EQ(sizeTimeTag(32768, 1716905520), "32768:1716905520");
    CHECK_STR_EQ(sizeTimeTag(0, 0), "0:0");
    // An unknown size is recorded as -1 rather than silently as 0.
    CHECK_STR_EQ(sizeTimeTag(-1, 1716905520), "-1:1716905520");
}

// ---------------------------------------------------------------------------
// dropboxPathState
// ---------------------------------------------------------------------------
// Dropbox says "the folder is already there" with a 409, the same status it
// uses for a mistyped path and for a file blocking the way.  Reading that
// wrong either fills the console with an error for the most ordinary thing a
// sync does, or syncs into a path that is not what was configured — so the
// real response bodies are pinned here.

TEST(remoteparse, dropbox_get_metadata_recognises_a_folder)
{
    std::string body = "{\".tag\": \"folder\", \"name\": \"test\", "
                       "\"path_lower\": \"/test\", \"id\": \"id:abc\"}";
    CHECK_EQ(dropboxPathState(0, body), DROPBOX_PATH_FOLDER);
}

TEST(remoteparse, dropbox_get_metadata_recognises_a_file_in_the_way)
{
    std::string body = "{\".tag\": \"file\", \"name\": \"test\", "
                       "\"path_lower\": \"/test\", \"size\": 12}";
    CHECK_EQ(dropboxPathState(0, body), DROPBOX_PATH_NOT_FOLDER);
}

TEST(remoteparse, dropbox_create_folder_success_is_a_folder)
{
    // create_folder_v2 wraps the entry in "metadata".
    std::string body = "{\"metadata\": {\".tag\": \"folder\", \"name\": \"test\", "
                       "\"path_lower\": \"/test\"}}";
    CHECK_EQ(dropboxPathState(0, body), DROPBOX_PATH_FOLDER);
}

TEST(remoteparse, dropbox_409_conflict_folder_means_it_is_already_there)
{
    // The exact body create_folder_v2 returns for an existing folder.
    std::string body = "{\"error\": {\".tag\": \"path\", \"path\": "
                       "{\".tag\": \"conflict\", \"conflict\": {\".tag\": \"folder\"}}}, "
                       "\"error_summary\": \"path/conflict/folder/\"}";
    CHECK_EQ(dropboxPathState(409, body), DROPBOX_PATH_FOLDER);
}

TEST(remoteparse, dropbox_409_not_found_means_it_has_to_be_created)
{
    std::string body = "{\"error\": {\".tag\": \"path\", \"path\": "
                       "{\".tag\": \"not_found\"}}, "
                       "\"error_summary\": \"path/not_found/\"}";
    CHECK_EQ(dropboxPathState(409, body), DROPBOX_PATH_MISSING);
}

TEST(remoteparse, dropbox_409_conflict_file_is_not_a_folder)
{
    std::string body = "{\"error_summary\": \"path/conflict/file/\"}";
    CHECK_EQ(dropboxPathState(409, body), DROPBOX_PATH_NOT_FOLDER);
}

TEST(remoteparse, dropbox_409_config_errors_are_not_success)
{
    // A mistyped Path= must not be swallowed as "already there".
    CHECK_EQ(dropboxPathState(409, "{\"error_summary\": \"path/malformed_path/\"}"),
             DROPBOX_PATH_ERROR);
    CHECK_EQ(dropboxPathState(409, "{\"error_summary\": \"path/no_write_permission/\"}"),
             DROPBOX_PATH_ERROR);
    CHECK_EQ(dropboxPathState(409, "{\"error_summary\": \"path/insufficient_space/\"}"),
             DROPBOX_PATH_ERROR);
}

TEST(remoteparse, dropbox_other_statuses_say_nothing_about_the_path)
{
    CHECK_EQ(dropboxPathState(429, "{\"error_summary\": \"too_many_requests/\"}"),
             DROPBOX_PATH_ERROR);
    CHECK_EQ(dropboxPathState(503, ""), DROPBOX_PATH_ERROR);
    // A network failure arrives as a negative curl code.
    CHECK_EQ(dropboxPathState(-1, ""), DROPBOX_PATH_ERROR);
}

TEST(remoteparse, dropbox_an_unreadable_success_is_not_a_verdict)
{
    // Better to skip the entry than to declare a path is not a folder on the
    // strength of a body that parsed to nothing.
    CHECK_EQ(dropboxPathState(0, ""), DROPBOX_PATH_ERROR);
    CHECK_EQ(dropboxPathState(0, "<html>proxy error</html>"), DROPBOX_PATH_ERROR);
}

// ---------------------------------------------------------------------------
// FTP: dropping TLS=try for an anonymous login
// ---------------------------------------------------------------------------
// Stock vsftpd accepts AUTH TLS and then refuses an anonymous login inside it
// ("530 Anonymous sessions may not use encryption").  Only that case may be
// retried in plaintext; a named user's password must never be.

TEST(ftptls, anonymous_with_try_falls_back)
{
    CHECK(ftpShouldRetryWithoutTls(FTP_TLS_TRY, "anonymous", "", true));
}

TEST(ftptls, ftp_user_with_try_falls_back)
{
    CHECK(ftpShouldRetryWithoutTls(FTP_TLS_TRY, "ftp", "", true));
}

TEST(ftptls, anonymous_is_matched_in_any_case)
{
    CHECK(ftpShouldRetryWithoutTls(FTP_TLS_TRY, "Anonymous", "", true));
    CHECK(ftpShouldRetryWithoutTls(FTP_TLS_TRY, "FTP", "", true));
    CHECK(!isAnonymousFtpUser("anonymous2"));
    CHECK(!isAnonymousFtpUser(" anonymous"));
    CHECK(!isAnonymousFtpUser(""));
}

TEST(ftptls, anonymous_name_with_a_password_does_not_fall_back)
{
    // A real account named "ftp" exists on some servers; its password must
    // not be resent in plaintext.  An anonymous login needs no Password=.
    CHECK(!ftpShouldRetryWithoutTls(FTP_TLS_TRY, "ftp", "s3cret", true));
    CHECK(!ftpShouldRetryWithoutTls(FTP_TLS_TRY, "anonymous", "me@example.com", true));
}

TEST(ftptls, named_user_with_try_does_not_fall_back)
{
    // Would resend the password in plaintext right after the server refused
    // it over TLS.
    CHECK(!ftpShouldRetryWithoutTls(FTP_TLS_TRY, "alice", "", true));
}

TEST(ftptls, anonymous_with_require_does_not_fall_back)
{
    CHECK(!ftpShouldRetryWithoutTls(FTP_TLS_REQUIRE, "anonymous", "", true));
    CHECK(!ftpShouldRetryWithoutTls(FTP_TLS_IMPLICIT, "anonymous", "", true));
}

TEST(ftptls, anonymous_with_none_does_not_fall_back)
{
    // Also what stops a second fallback: once TLS has been dropped the
    // provider asks with FTP_TLS_NONE.
    CHECK(!ftpShouldRetryWithoutTls(FTP_TLS_NONE, "anonymous", "", true));
}

TEST(ftptls, only_a_denied_login_falls_back)
{
    CHECK(!ftpShouldRetryWithoutTls(FTP_TLS_TRY, "anonymous", "", false));
}

// ---------------------------------------------------------------------------
// FTP: what a refused path means
// ---------------------------------------------------------------------------
// libcurl CWDs into a directory before listing it and reports a 550 as
// CURLE_REMOTE_ACCESS_DENIED, never as "not found" — every server in
// testinfra/ does this for a folder that does not exist yet:
//
//   curl -u u:p "ftp://host/missing/*"   -> rc 9 (CWD refused)
//   curl -u u:p "ftp://host/missing.txt" -> rc 78 (file not found)

TEST(ftprefusal, refused_cwd_while_listing_is_an_empty_folder)
{
    // The sync folder on a first sync: FTP creates it only at upload.
    CHECK_EQ(ftpRefusalOutcome(FTP_REQUEST_LIST, FTP_REFUSED_DIRECTORY), FTP_OUTCOME_EMPTY);
}

TEST(ftprefusal, refused_cwd_into_the_base_path_is_an_empty_folder)
{
    // connect() lists Path= the same way, so Path=does/not/exist/yet goes on.
    CHECK(ftpRefusalOutcome(FTP_REQUEST_LIST, FTP_REFUSED_DIRECTORY) != FTP_OUTCOME_FATAL);
}

TEST(ftprefusal, file_not_found_while_listing_is_an_empty_folder)
{
    CHECK_EQ(ftpRefusalOutcome(FTP_REQUEST_LIST, FTP_REFUSED_FILE), FTP_OUTCOME_EMPTY);
}

TEST(ftprefusal, refused_folder_at_upload_fails_that_file_only)
{
    // Where a forbidden folder surfaces, since listing cannot tell it from a
    // missing one.  Never "empty": that would read as a successful upload.
    CHECK_EQ(ftpRefusalOutcome(FTP_REQUEST_UPLOAD, FTP_REFUSED_DIRECTORY),
             FTP_OUTCOME_THIS_FILE);
    CHECK_EQ(ftpRefusalOutcome(FTP_REQUEST_UPLOAD, FTP_REFUSED_FILE), FTP_OUTCOME_THIS_FILE);
}

TEST(ftprefusal, missing_file_at_download_fails_that_file_only)
{
    CHECK_EQ(ftpRefusalOutcome(FTP_REQUEST_FILE, FTP_REFUSED_FILE), FTP_OUTCOME_THIS_FILE);
}

TEST(ftprefusal, refused_folder_of_a_listed_file_stops_the_run)
{
    CHECK_EQ(ftpRefusalOutcome(FTP_REQUEST_FILE, FTP_REFUSED_DIRECTORY), FTP_OUTCOME_FATAL);
}

// ---------------------------------------------------------------------------
// WebDAV: MKCOL on a folder that may already be there
// ---------------------------------------------------------------------------
// Apache in testinfra/: MKCOL new folder -> 201, the same again -> 405.

TEST(webdavmkcol, created)
{
    CHECK_EQ(webdavMkcolResult(0, 201), WEBDAV_MKCOL_CREATED);
}

TEST(webdavmkcol, 405_means_it_is_already_there)
{
    CHECK_EQ(webdavMkcolResult(405, 405), WEBDAV_MKCOL_EXISTS);
}

TEST(webdavmkcol, other_refusals_fail)
{
    CHECK_EQ(webdavMkcolResult(409, 409), WEBDAV_MKCOL_FAILED); // a parent is missing
    CHECK_EQ(webdavMkcolResult(403, 403), WEBDAV_MKCOL_FAILED);
    CHECK_EQ(webdavMkcolResult(507, 507), WEBDAV_MKCOL_FAILED);
}

TEST(webdavmkcol, a_network_error_is_not_a_status)
{
    // _performWithRetry() returns the curl code; the status of the last
    // attempt must not be read on its own.
    CHECK_EQ(webdavMkcolResult(7, 0), WEBDAV_MKCOL_FAILED);
    CHECK_EQ(webdavMkcolResult(28, 405), WEBDAV_MKCOL_FAILED);
    CHECK_EQ(webdavMkcolResult(-1, 405), WEBDAV_MKCOL_FAILED);
}

// ---------------------------------------------------------------------------
// WebDAV: what one answer means (#82)
// ---------------------------------------------------------------------------
// Stock Apache (DavDepthInfinity Off) answers PROPFIND Depth: infinity with 403
// to an account it has just let in; Nextcloud answers 507.

TEST(webdavstatus, a_depth_refusal_is_expected_not_a_failed_login)
{
    CHECK_EQ(webdavStatusAction(403, WEBDAV_EXPECT_DEPTH_REFUSAL, true), WEBDAV_STATUS_EXPECTED);
    CHECK_EQ(webdavStatusAction(403, WEBDAV_EXPECT_DEPTH_REFUSAL, false), WEBDAV_STATUS_EXPECTED);
}

TEST(webdavstatus, nextclouds_507_is_not_waited_out)
{
    CHECK_EQ(webdavStatusAction(507, WEBDAV_EXPECT_DEPTH_REFUSAL, true), WEBDAV_STATUS_EXPECTED);
    // Without the expectation a 507 is a busy server, retried.
    CHECK_EQ(webdavStatusAction(507, 0, true), WEBDAV_STATUS_RETRY);
}

TEST(webdavstatus, a_wrong_password_stays_a_failed_login)
{
    // 401 is never a depth refusal, not even on the infinite listing.
    CHECK_EQ(webdavStatusAction(401, WEBDAV_EXPECT_DEPTH_REFUSAL, true), WEBDAV_STATUS_AUTH_FATAL);
    // While connecting, a 403 on any other request is a refused login too.
    CHECK_EQ(webdavStatusAction(403, 0, true), WEBDAV_STATUS_AUTH_FATAL);
    CHECK_EQ(webdavStatusAction(403, 404, true), WEBDAV_STATUS_AUTH_FATAL);
    CHECK_EQ(webdavStatusAction(403, WEBDAV_MKCOL_EXISTS_STATUS, true), WEBDAV_STATUS_AUTH_FATAL);
}

TEST(webdavstatus, a_forbidden_file_after_connecting_is_that_files_error)
{
    // One forbidden name must not end the whole remote (#61 B7).
    CHECK_EQ(webdavStatusAction(403, 0, true, false), WEBDAV_STATUS_ERROR);
    CHECK_EQ(webdavStatusAction(403, 0, false, false), WEBDAV_STATUS_ERROR);
    // A wrong password is fatal whenever it shows.
    CHECK_EQ(webdavStatusAction(401, 0, true, false), WEBDAV_STATUS_AUTH_FATAL);
}

TEST(webdavstatus, other_answers)
{
    CHECK_EQ(webdavStatusAction(207, WEBDAV_EXPECT_DEPTH_REFUSAL, true), WEBDAV_STATUS_OK);
    CHECK_EQ(webdavStatusAction(201, 0, true), WEBDAV_STATUS_OK);
    CHECK_EQ(webdavStatusAction(405, WEBDAV_MKCOL_EXISTS_STATUS, true), WEBDAV_STATUS_EXPECTED);
    CHECK_EQ(webdavStatusAction(404, 404, true), WEBDAV_STATUS_EXPECTED);
    CHECK_EQ(webdavStatusAction(404, 0, true), WEBDAV_STATUS_ERROR);
    CHECK_EQ(webdavStatusAction(429, 0, true), WEBDAV_STATUS_RETRY);
    CHECK_EQ(webdavStatusAction(503, 0, false), WEBDAV_STATUS_ERROR); // out of attempts
    CHECK_EQ(webdavStatusAction(409, WEBDAV_EXPECT_DEPTH_REFUSAL, true), WEBDAV_STATUS_ERROR);
}

TEST(webdavstatus, expected_matches)
{
    CHECK(webdavStatusExpected(403, WEBDAV_EXPECT_DEPTH_REFUSAL));
    CHECK(webdavStatusExpected(507, WEBDAV_EXPECT_DEPTH_REFUSAL));
    CHECK(!webdavStatusExpected(401, WEBDAV_EXPECT_DEPTH_REFUSAL));
    CHECK(!webdavStatusExpected(405, 0)); // 0 expects nothing
    CHECK(!webdavStatusExpected(0, 0));
    CHECK(webdavStatusExpected(405, 405));
}

// ---------------------------------------------------------------------------
// A remote that cannot be reached any more (#83)
// ---------------------------------------------------------------------------

TEST(connfail, two_slow_requests_in_a_row_give_up)
{
    // A dead server: each request waits out the connect timeout.
    ConnectionFailures f;
    CHECK(!f.gaveUp(1000));
    CHECK(f.gaveUp(1000 + 150));
    CHECK_EQ(f.count(), REMOTE_UNREACHABLE_AFTER);
}

TEST(connfail, a_short_outage_of_fast_failures_is_waited_out)
{
    // No route while the 3DS re-associates: each request fails in ~4 s.
    // Not given up on before REMOTE_UNREACHABLE_SECONDS have passed.
    ConnectionFailures f;
    CHECK(!f.gaveUp(1000));
    CHECK(!f.gaveUp(1004));
    CHECK(!f.gaveUp(1008));
    CHECK(!f.gaveUp(1000 + REMOTE_UNREACHABLE_SECONDS - 1));
    CHECK(f.gaveUp(1000 + REMOTE_UNREACHABLE_SECONDS));
}

TEST(connfail, a_brief_drop_keeps_the_remote)
{
    // One file fails on a Wi-Fi hiccup, the next one works: the remote stays,
    // however much time passes between them.
    ConnectionFailures f;
    for (int i = 0; i < 10; i++)
    {
        CHECK(!f.gaveUp(1000 + i * 200));
        f.answered();
        CHECK_EQ(f.count(), 0);
    }
}

TEST(connfail, any_answer_resets_the_clock_too)
{
    ConnectionFailures f;
    CHECK(!f.gaveUp(1000));
    f.answered();
    CHECK(!f.gaveUp(2000)); // counts from 2000 now, not 1000
    CHECK(!f.gaveUp(2010));
    CHECK(f.gaveUp(2000 + REMOTE_UNREACHABLE_SECONDS));
}

TEST(connfail, a_clock_set_back_counts_as_time_passed)
{
    ConnectionFailures f;
    CHECK(!f.gaveUp(5000));
    CHECK(f.gaveUp(100));
}

// ---------------------------------------------------------------------------
// FTP: moving an upload into place
// ---------------------------------------------------------------------------
// Checked with the curl CLI against a logging server: POSTQUOTE runs after
// "CWD saves", so "RNFR saves/a.sav.3dstmp" is answered 550 and the upload
// fails; "RNFR a.sav.3dstmp" works.

TEST(ftpreplace, names_the_file_alone)
{
    std::vector<std::string> c =
        ftpReplaceCommands("saves/Game/a b.sav", "saves/Game/a b.sav.3dstmp");
    CHECK_EQ(c.size(), (size_t)3);
    CHECK_STR_EQ(c[0], "*DELE a b.sav");
    CHECK_STR_EQ(c[1], "RNFR a b.sav.3dstmp");
    CHECK_STR_EQ(c[2], "RNTO a b.sav");
}

TEST(ftpreplace, a_file_in_the_login_directory)
{
    std::vector<std::string> c = ftpReplaceCommands("a.sav", "a.sav.3dstmp");
    CHECK_STR_EQ(c[0], "*DELE a.sav");
    CHECK_STR_EQ(c[1], "RNFR a.sav.3dstmp");
    CHECK_STR_EQ(c[2], "RNTO a.sav");
}

// ---------------------------------------------------------------------------
// WebDAV: reading back a file's tag after its upload
// ---------------------------------------------------------------------------
// Apache mod_dav's answer to PROPFIND Depth: 0 on a file: one <response>
// for the file itself, which parseDavResponses() skips as the root.  The tag
// read here must equal what a listing reports for the same file, or the next
// sync sees every uploaded file as changed on the server.

static const char *APACHE_FILE_DEPTH0 =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
    "<D:multistatus xmlns:D=\"DAV:\" xmlns:ns0=\"DAV:\">\n"
    "<D:response xmlns:lp1=\"DAV:\" xmlns:lp2=\"http://apache.org/dav/props/\">\n"
    "<D:href>/dav/saves/Pokemon%20Ceruleum.sav</D:href>\n"
    "<D:propstat>\n<D:prop>\n<lp1:resourcetype/>\n"
    "<lp1:getcontentlength>131072</lp1:getcontentlength>\n"
    "<lp1:getlastmodified>Wed, 28 Oct 2026 17:04:25 GMT</lp1:getlastmodified>\n"
    "<lp1:getetag>\"20000-6427f0e5e0a8c\"</lp1:getetag>\n"
    "</D:prop>\n<D:status>HTTP/1.1 200 OK</D:status>\n</D:propstat>\n"
    "</D:response>\n</D:multistatus>\n";

TEST(webdav_selftag, reads_the_file_a_depth0_propfind_describes)
{
    CHECK_STR_EQ(davSelfTag(APACHE_FILE_DEPTH0), "20000-6427f0e5e0a8c");
}

TEST(webdav_selftag, matches_what_a_listing_reports)
{
    // The same response as part of a listing of /dav/saves/.
    std::vector<DavEntry> listed;
    parseDavResponses(APACHE_FILE_DEPTH0, "/dav/saves/", listed);
    CHECK_EQ(listed.size(), (size_t)1);
    if (!listed.empty())
        CHECK_STR_EQ(listed[0].tag, davSelfTag(APACHE_FILE_DEPTH0));
}

TEST(webdav_selftag, falls_back_like_a_listing_without_an_etag)
{
    const char *noEtag =
        "<multistatus><response><href>/dav/a.sav</href><propstat><prop>"
        "<getcontentlength>5</getcontentlength>"
        "<getlastmodified>Wed, 28 Oct 2026 17:04:25 GMT</getlastmodified>"
        "</prop></propstat></response></multistatus>";
    CHECK_STR_EQ(davSelfTag(noEtag), "5:Wed, 28 Oct 2026 17:04:25 GMT");
}

TEST(webdav_selftag, nothing_to_read_is_empty)
{
    CHECK_STR_EQ(davSelfTag(""), "");
    CHECK_STR_EQ(davSelfTag("<multistatus/>"), "");
    CHECK_STR_EQ(davSelfTag("<multistatus><response><href>/x</href></response></multistatus>"), "");
}

// ---------------------------------------------------------------------------
// SMB session probing
// ---------------------------------------------------------------------------

TEST(smbprobe, a_busy_session_is_not_probed)
{
    CHECK(!smbShouldProbe(1000, 1000, false));
    CHECK(!smbShouldProbe(1000, 1000 + SMB_IDLE_PROBE_SECONDS - 1, false));
}

TEST(smbprobe, an_idle_session_is_probed)
{
    // A conflict prompt left for a minute, or a long turn of another remote.
    CHECK(smbShouldProbe(1000, 1000 + SMB_IDLE_PROBE_SECONDS, false));
    CHECK(smbShouldProbe(1000, 1000 + 3600, false));
}

TEST(smbprobe, a_failed_request_is_followed_by_a_probe)
{
    // A connection that broke mid-transfer fails that file; the next request
    // finds out whether the session is still there before relying on it.
    CHECK(smbShouldProbe(1000, 1000, true));
}

TEST(smbprobe, a_clock_set_backwards_counts_as_idle)
{
    CHECK(smbShouldProbe(1000, 400, false));
}

// ---------------------------------------------------------------------------
// Google Drive token refresh
// ---------------------------------------------------------------------------
TEST(driverefresh, an_own_client_refreshes_at_google_with_its_secret)
{
    std::string url;
    std::string body = driveRefreshRequest("id.apps", "s3cr+t", "1//0g-tok/en", url);
    CHECK_STR_EQ(url, "https://oauth2.googleapis.com/token");
    // '/' and '+' are encoded: refresh tokens carry '/', secrets may carry '+'.
    CHECK_STR_EQ(body, "grant_type=refresh_token&refresh_token=1%2F%2F0g-tok%2Fen"
                       "&client_id=id.apps&client_secret=s3cr%2Bt");
}

TEST(driverefresh, without_a_secret_it_is_3dsyncs_client_through_the_site)
{
    // The Worker adds client_id and client_secret itself, and answers like
    // Google; nothing about the client is sent from the 3DS.
    std::string url;
    std::string body = driveRefreshRequest("", "", "1//0g", url);
    CHECK_STR_EQ(url, "https://3dsync.vllni.dev/api/google/token");
    CHECK_STR_EQ(body, "grant_type=refresh_token&refresh_token=1%2F%2F0g");
    // A client ID left in the file without its secret changes nothing.
    CHECK_STR_EQ(driveRefreshRequest("id.apps", "", "1//0g", url), body);
    CHECK_STR_EQ(url, "https://3dsync.vllni.dev/api/google/token");
}

TEST(remoteparse, a_listed_size_is_plain_digits_or_unknown)
{
    CHECK_EQ(parseListedSize("0"), 0LL);
    CHECK_EQ(parseListedSize("32768"), 32768LL);
    CHECK_EQ(parseListedSize("999999999999999999"), 999999999999999999LL);
    // Unknown, so the download is not checked against it: never a failure.
    CHECK_EQ(parseListedSize(""), -1LL);
    CHECK_EQ(parseListedSize("12kB"), -1LL);
    CHECK_EQ(parseListedSize("-5"), -1LL);
    CHECK_EQ(parseListedSize(" 12"), -1LL);
    CHECK_EQ(parseListedSize("+12"), -1LL);
    CHECK_EQ(parseListedSize("9999999999999999999999"), -1LL);
}

TEST(remoteparse, a_listing_stops_past_its_depth_or_its_folder_budget)
{
    RemoteListLimits limits;
    CHECK(limits.refuse("/saves") == NULL);
    // Unsafe names are entered: the engine reports the files inside.
    CHECK(limits.refuse("/saves/\x1b[31mred") == NULL);

    std::string deep;
    for (int i = 0; i < REMOTE_MAX_DEPTH; i++)
        deep += "/d";
    CHECK(limits.refuse(deep) == NULL);
    CHECK(limits.refuse(deep + "/d") != NULL);

    // Two symlinks back to their parent: every level doubles the folders.
    RemoteListLimits loop;
    int entered = 0;
    while (loop.refuse("/a/b") == NULL && entered <= REMOTE_MAX_FOLDERS)
        entered++;
    CHECK_EQ(entered, REMOTE_MAX_FOLDERS);
}

TEST(remoteparse, a_brace_in_a_drive_name_keeps_the_rest_of_its_object)
{
    // Drive's files.list shape.  Cut at the first '}', the md5Checksum and
    // size the download is checked against would be lost.
    std::string response =
        "{\"nextPageToken\": \"p\", \"files\": ["
        "{\"id\": \"1\", \"name\": \"a}b.sav\", \"md5Checksum\": \"abc\", \"size\": \"5\"},"
        "{\"id\": \"2\", \"name\": \"c.sav\", \"size\": \"7\"}]}";
    std::vector<std::string> objects;
    jsonSplitArray(response, "files", objects);
    CHECK_EQ(objects.size(), (size_t)2);
    if (objects.size() == 2)
    {
        CHECK_STR_EQ(jsonString(objects[0], "name"), "a}b.sav");
        CHECK_STR_EQ(jsonString(objects[0], "md5Checksum"), "abc");
        CHECK_EQ(parseListedSize(jsonString(objects[0], "size")), 5LL);
        CHECK_EQ(parseListedSize(jsonString(objects[1], "size")), 7LL);
    }
}

// ---------------------------------------------------------------------------
// A token request that fails is blamed on the token only when the server
// said so; no answer at all is the network.

TEST(tokenfailure, no_answer_is_the_network)
{
    CHECK_EQ(classifyTokenFailure(0, false, true), TOKEN_UNREACHABLE);
}

TEST(tokenfailure, start_wins)
{
    CHECK_EQ(classifyTokenFailure(0, true, false), TOKEN_CANCELLED);
    CHECK_EQ(classifyTokenFailure(401, true, false), TOKEN_CANCELLED);
}

TEST(tokenfailure, a_400_or_401_rejects_the_token)
{
    CHECK_EQ(classifyTokenFailure(400, false, false), TOKEN_REJECTED);
    CHECK_EQ(classifyTokenFailure(401, false, false), TOKEN_REJECTED);
}

TEST(tokenfailure, server_errors_are_the_server)
{
    CHECK_EQ(classifyTokenFailure(429, false, false), TOKEN_SERVER);
    CHECK_EQ(classifyTokenFailure(500, false, false), TOKEN_SERVER);
    CHECK_EQ(classifyTokenFailure(503, false, false), TOKEN_SERVER);
}

TEST(tokenfailure, anything_else_is_other)
{
    CHECK_EQ(classifyTokenFailure(403, false, false), TOKEN_OTHER);
    CHECK_EQ(classifyTokenFailure(404, false, false), TOKEN_OTHER);
}

TEST(tokenfailure, no_answer_without_a_connection_error_was_reported)
{
    // A certificate error: its help points at the clock or a proxy, so the
    // token code must not add "check the Wi-Fi".
    CHECK_EQ(classifyTokenFailure(0, false, false), TOKEN_REPORTED);
}

TEST(tokenfailure, a_transfer_error_after_a_status_is_classified_by_the_status)
{
    CHECK_EQ(classifyTokenFailure(200, false, true), TOKEN_OTHER);
    CHECK_EQ(classifyTokenFailure(503, false, true), TOKEN_SERVER);
}

// ---------------------------------------------------------------------------
// Google Drive (#60)

TEST(drive, waits_out_rate_limits_and_busy_servers)
{
    CHECK_EQ(driveErrorAction(429, "", true, true), DRIVE_RETRY_RATE);
    CHECK_EQ(driveErrorAction(403, "userRateLimitExceeded", true, true), DRIVE_RETRY_RATE);
    CHECK_EQ(driveErrorAction(503, "", true, true), DRIVE_RETRY_SERVER);
    CHECK_EQ(driveErrorAction(500, "backendError", true, true), DRIVE_RETRY_SERVER);
    // Out of attempts: this request fails, the run goes on.
    CHECK_EQ(driveErrorAction(503, "", false, true), DRIVE_THIS_FILE);
    CHECK_EQ(driveErrorAction(429, "", false, true), DRIVE_THIS_FILE);
}

TEST(drive, a_401_refreshes_once_then_is_fatal)
{
    CHECK_EQ(driveErrorAction(401, "authError", true, true), DRIVE_REFRESH);
    CHECK_EQ(driveErrorAction(401, "authError", true, false), DRIVE_FATAL_AUTH);
}

TEST(drive, a_403_about_one_file_is_that_files_alone)
{
    CHECK_EQ(driveErrorAction(403, "fileNotDownloadable", true, true), DRIVE_THIS_FILE);
    CHECK_EQ(driveErrorAction(403, "cannotDownloadAbusiveFile", true, true), DRIVE_THIS_FILE);
    CHECK_EQ(driveErrorAction(403, "appNotAuthorizedToFile", true, true), DRIVE_THIS_FILE);
    CHECK_EQ(driveErrorAction(403, "accessNotConfigured", true, true), DRIVE_FATAL_ACCESS);
    CHECK_EQ(driveErrorAction(403, "", true, true), DRIVE_FATAL_ACCESS);
    CHECK_EQ(driveErrorAction(404, "notFound", true, true), DRIVE_THIS_FILE);
}

TEST(drive, google_native_items_have_no_bytes)
{
    CHECK(driveIsGoogleNative("application/vnd.google-apps.document"));
    CHECK(driveIsGoogleNative("application/vnd.google-apps.shortcut"));
    CHECK(!driveIsGoogleNative("application/vnd.google-apps.folder"));
    CHECK(!driveIsGoogleNative("application/octet-stream"));
    CHECK(!driveIsGoogleNative(""));
}

TEST(drive, reads_the_reason_of_an_error_body)
{
    const char *body =
        "{\"error\":{\"code\":403,\"message\":\"Only files with binary content can be downloaded.\","
        "\"errors\":[{\"domain\":\"global\",\"reason\":\"fileNotDownloadable\",\"message\":\"x\"}]}}";
    CHECK_STR_EQ(driveErrorReason(body), "fileNotDownloadable");
    CHECK_STR_EQ(driveErrorReason("{}"), "");
    CHECK_STR_EQ(driveErrorReason(""), "");
}
