// The local side of a transfer: a download may only replace a save once all of
// it is on the card, a swap that fails must give the old copy back, and what
// an interrupted transfer leaves behind must never be synced as a save.

#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>

#include "framework.h"
#include "mocks.h"

#include "../source/utils/fsutil.h"

namespace
{

// A download's temp file holding contents, opened for finishDownload().
FILE *tempWith(const TempDir &dir, const std::string &relPath, const std::string &contents,
               std::string &tmpPath)
{
    FILE *fp = openTempFor(dir.path() + relPath, tmpPath);
    if (fp)
        fwrite(contents.data(), 1, contents.size(), fp);
    return fp;
}

std::string fakeHash(const std::string &path)
{
    FILE *fp = fopen(path.c_str(), "rb");
    if (!fp)
        return "";
    std::string out;
    char buf[64];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
        out.append(buf, n);
    fclose(fp);
    return "hash:" + out;
}

std::vector<std::string> sorted(std::vector<std::string> v)
{
    std::sort(v.begin(), v.end());
    return v;
}

} // namespace

TEST(fsutil, a_temp_file_can_be_read_back)
{
    // Curl::downloadedBody() reads a download's error body from it (#60 S7):
    // opened write-only, every Drive download 403 lost its reason.
    TempDir dir;
    std::string tmpPath;
    FILE *fp = tempWith(dir, "/r.sav", "{\"reason\":\"x\"}", tmpPath);
    CHECK(fp != NULL);
    fflush(fp);
    CHECK_EQ(fseek(fp, 0, SEEK_SET), 0);
    char buf[32] = {0};
    CHECK_EQ(fread(buf, 1, sizeof(buf) - 1, fp), (size_t)14);
    CHECK_STR_EQ(std::string(buf), "{\"reason\":\"x\"}");
    CHECK(ferror(fp) == 0);
    fclose(fp);
    remove(tmpPath.c_str());
}

TEST(fsutil, a_complete_download_replaces_the_file)
{
    TempDir dir;
    dir.write("/a.sav", "old");
    std::string tmp;
    FILE *fp = tempWith(dir, "/a.sav", "new!", tmp);
    CHECK(fp != NULL);

    DownloadCheck check;
    check.received = 4;
    check.hashOf = fakeHash;
    check.expectedHash = "hash:new!";
    CHECK(finishDownload(fp, tmp, dir.path() + "/a.sav", check));
    CHECK_STR_EQ(dir.read("/a.sav"), "new!");
    CHECK(!dir.exists("/a.sav.3dstmp"));
    CHECK(!dir.exists("/a.sav.3dsbak"));
}

TEST(fsutil, a_download_short_of_what_was_received_keeps_the_old_file)
{
    TempDir dir;
    dir.write("/a.sav", "old");
    std::string tmp;
    FILE *fp = tempWith(dir, "/a.sav", "ne", tmp);

    DownloadCheck check;
    check.received = 4; // two bytes never reached the card
    CHECK(!finishDownload(fp, tmp, dir.path() + "/a.sav", check));
    CHECK_STR_EQ(dir.read("/a.sav"), "old");
    CHECK(!dir.exists("/a.sav.3dstmp"));
}

TEST(fsutil, a_download_with_the_wrong_hash_keeps_the_old_file)
{
    TempDir dir;
    dir.write("/a.sav", "old");
    std::string tmp;
    FILE *fp = tempWith(dir, "/a.sav", "bad!", tmp);

    DownloadCheck check;
    check.received = 4;
    check.hashOf = fakeHash;
    check.expectedHash = "hash:new!";
    CHECK(!finishDownload(fp, tmp, dir.path() + "/a.sav", check));
    CHECK_STR_EQ(dir.read("/a.sav"), "old");
    CHECK(!dir.exists("/a.sav.3dstmp"));
}

TEST(fsutil, no_published_hash_skips_the_content_check)
{
    TempDir dir;
    std::string tmp;
    FILE *fp = tempWith(dir, "/new.sav", "data", tmp);

    DownloadCheck check;
    check.received = 4;
    check.hashOf = fakeHash; // the remote listed no hash for this file
    CHECK(finishDownload(fp, tmp, dir.path() + "/new.sav", check));
    CHECK_STR_EQ(dir.read("/new.sav"), "data");
}

TEST(fsutil, a_write_that_fails_at_close_keeps_the_old_file)
{
    TempDir dir;
    dir.write("/a.sav", "old");
    std::string tmp;
    FILE *fp = tempWith(dir, "/a.sav", "", tmp);
    fclose(fp);
    // /dev/full accepts writes into the buffer and refuses the flush, which
    // is what a full SD card does at the last fclose().
    fp = fopen("/dev/full", "w");
    CHECK(fp != NULL);
    if (!fp)
        return;
    fputs("new", fp);

    CHECK(!finishDownload(fp, tmp, dir.path() + "/a.sav", DownloadCheck()));
    CHECK_STR_EQ(dir.read("/a.sav"), "old");
    CHECK(!dir.exists("/a.sav.3dstmp"));
}

TEST(fsutil, a_failed_swap_restores_the_backup)
{
    TempDir dir;
    dir.write("/a.sav", "old");
    // No temp file to rename in: the swap fails after the original was parked.
    CHECK(!replaceLocalFile(dir.path() + "/missing.3dstmp", dir.path() + "/a.sav"));
    CHECK_STR_EQ(dir.read("/a.sav"), "old");
    CHECK(!dir.exists("/a.sav.3dsbak"));
}

TEST(fsutil, listing_skips_transfer_leftovers)
{
    TempDir dir;
    dir.write("/a.sav", "a");
    dir.write("/a.sav.3dstmp", "half");
    dir.write("/a.sav.3dsbak", "older");
    dir.write("/sub/b.sav", "b");
    dir.write("/sub/b.sav.3dstmp", "half");

    std::vector<std::string> files = sorted(listLocalFiles(dir.path(), true));
    CHECK_EQ(files.size(), (size_t)2);
    if (files.size() == 2)
    {
        CHECK_STR_EQ(files[0], "/a.sav");
        CHECK_STR_EQ(files[1], "/sub/b.sav");
    }
    // A backup beside its original is left for the user, not deleted.
    CHECK(dir.exists("/a.sav.3dsbak"));
}

TEST(fsutil, a_backup_without_its_original_is_restored)
{
    TempDir dir;
    // replaceLocalFile() parked the save and stopped before the new one
    // arrived: the backup is the last good copy.
    dir.write("/a.sav.3dsbak", "last good");
    dir.write("/a.sav.3dstmp", "half");

    std::vector<std::string> files = listLocalFiles(dir.path(), true);
    CHECK_EQ(files.size(), (size_t)1);
    if (files.size() == 1)
        CHECK_STR_EQ(files[0], "/a.sav");
    CHECK_STR_EQ(dir.read("/a.sav"), "last good");
    CHECK(!dir.exists("/a.sav.3dsbak"));
}

TEST(fsutil, a_shallow_listing_leaves_subfolders_out)
{
    TempDir dir;
    dir.write("/a.sav", "a");
    dir.write("/sub/b.sav", "b");

    std::vector<std::string> files = listLocalFiles(dir.path(), false);
    CHECK_EQ(files.size(), (size_t)1);
    if (files.size() == 1)
        CHECK_STR_EQ(files[0], "/a.sav");
}

TEST(fsutil, a_missing_folder_lists_nothing)
{
    TempDir dir;
    CHECK_EQ(listLocalFiles(dir.path() + "/nope", true).size(), (size_t)0);
}

TEST(fsutil, a_backup_alone_is_stale_and_not_restored)
{
    TempDir dir;
    // Its save was deleted since; no swap is in flight.  Bringing it back
    // would push an old version to every remote.
    dir.write("/a.sav.3dsbak", "old");
    CHECK(listLocalFiles(dir.path(), true).empty());
    CHECK(!dir.exists("/a.sav"));
    CHECK(dir.exists("/a.sav.3dsbak"));
}

TEST(fsutil, a_backup_beside_a_comparison_copy_is_restored)
{
    TempDir dir;
    // A conflict's comparison copy was being moved into place.
    dir.write("/a.sav.3dsbak", "last good");
    dir.write("/a.sav.compare1.3dstmp", "remote");
    std::vector<std::string> files = listLocalFiles(dir.path(), true);
    CHECK_EQ(files.size(), (size_t)1);
    CHECK_STR_EQ(dir.read("/a.sav"), "last good");
}

TEST(fsutil, a_folder_named_like_a_temp_file_proves_no_swap)
{
    TempDir dir;
    // Only a regular <name>.3dstmp is a transfer in flight.
    dir.write("/a.sav.3dsbak", "old");
    dir.write("/a.sav.3dstmp/x", "y");
    std::vector<std::string> files = listLocalFiles(dir.path(), true);
    CHECK(std::find(files.begin(), files.end(), "/a.sav") == files.end());
    CHECK(!dir.exists("/a.sav"));
    CHECK(dir.exists("/a.sav.3dsbak"));
}

TEST(fsutil, only_a_temp_file_into_the_same_name_counts)
{
    TempDir dir;
    // a.savX.3dstmp and a.sav.compareX.3dstmp go elsewhere, not into a.sav.
    dir.write("/a.sav.3dsbak", "old");
    dir.write("/a.savX.3dstmp", "y");
    dir.write("/a.sav.compareX.3dstmp", "z");
    CHECK(listLocalFiles(dir.path(), true).empty());
    CHECK(!dir.exists("/a.sav"));
}

TEST(fsutil, a_backup_in_upper_case_is_still_a_backup)
{
    TempDir dir;
    dir.write("/a.sav", "current");
    dir.write("/a.sav.3DSBAK", "older");
    std::vector<std::string> files = listLocalFiles(dir.path(), true);
    CHECK_EQ(files.size(), (size_t)1);
    if (files.size() == 1)
        CHECK_STR_EQ(files[0], "/a.sav");
}

TEST(fsutil, a_download_into_a_missing_file_retires_a_stale_backup)
{
    TempDir dir;
    // The listing left this backup as stale, and the engine downloads the
    // save again.  Cut off mid-download, the half temp file beside the backup
    // would look like a cut-off swap and bring the old version back.
    dir.write("/a.sav.3dsbak", "old");
    std::string tmpPath;
    FILE *fp = openTempFor(dir.path() + "/a.sav", tmpPath);
    CHECK(fp != NULL);
    if (fp)
    {
        fputs("half", fp);
        fclose(fp);
    }
    CHECK(!dir.exists("/a.sav.3dsbak"));
    CHECK(listLocalFiles(dir.path(), true).empty());
    CHECK(!dir.exists("/a.sav"));
}

TEST(fsutil, a_download_over_an_existing_file_keeps_its_name_free)
{
    TempDir dir;
    // With the file there, its backup is replaceLocalFile()'s to clear.
    dir.write("/a.sav", "current");
    dir.write("/a.sav.3dsbak", "stale");
    std::string tmpPath;
    FILE *fp = openTempFor(dir.path() + "/a.sav", tmpPath);
    CHECK(fp != NULL);
    if (fp)
        fclose(fp);
    CHECK(dir.exists("/a.sav.3dsbak"));
    CHECK_STR_EQ(dir.read("/a.sav"), "current");
}

TEST(fsutil, a_parked_temp_file_is_never_restored)
{
    TempDir dir;
    dir.write("/a.sav.compare1.3dstmp.3dsbak", "x");
    dir.write("/a.sav.compare1.3dstmp.3dstmp", "y");
    CHECK(listLocalFiles(dir.path(), true).empty());
    CHECK(!dir.exists("/a.sav.compare1.3dstmp"));
}

TEST(fsutil, a_stale_backup_does_not_block_the_next_swap)
{
    TempDir dir;
    // A swap that finished but could not remove its backup.  On FAT the
    // backup would make every later rename onto it fail.
    dir.write("/a.sav", "current");
    dir.write("/a.sav.3dsbak", "stale");
    dir.write("/a.sav.3dstmp", "new");
    CHECK(replaceLocalFile(dir.path() + "/a.sav.3dstmp", dir.path() + "/a.sav"));
    CHECK_STR_EQ(dir.read("/a.sav"), "new");
    CHECK(!dir.exists("/a.sav.3dsbak"));
}

TEST(fsutil, a_download_shorter_than_listed_keeps_the_old_file)
{
    TempDir dir;
    dir.write("/a.sav", "old");
    std::string tmp;
    FILE *fp = tempWith(dir, "/a.sav", "ne", tmp);

    DownloadCheck check;
    check.received = 2;     // all of it reached the card...
    check.expectedSize = 4; // ...but the server stopped early
    CHECK(!finishDownload(fp, tmp, dir.path() + "/a.sav", check));
    CHECK_STR_EQ(dir.read("/a.sav"), "old");
    CHECK(!dir.exists("/a.sav.3dstmp"));
}

TEST(fsutil, a_download_larger_than_the_buffer_reaches_the_card_whole)
{
    // Written in libcurl's pieces past TRANSFER_BUFFER, then started over as
    // a retry does (Curl::rewindDownloadFile()): what sat in the buffer must
    // neither be lost nor land after the truncation.
    TempDir dir;
    std::string tmp;
    FILE *fp = openTempFor(dir.path() + "/big.sav", tmp);
    CHECK(fp != NULL);
    std::string piece(16 * 1024, 'x');
    for (int i = 0; i < 13; i++)
        CHECK_EQ(fwrite(piece.data(), 1, piece.size(), fp), piece.size());
    rewind(fp);
    CHECK_EQ(ftruncate(fileno(fp), 0), 0);

    std::string contents;
    for (int i = 0; i < 20; i++)
        contents += std::string(16 * 1024, (char)('a' + i));
    for (int i = 0; i < 20; i++)
        CHECK_EQ(fwrite(contents.data() + i * 16 * 1024, 1, 16 * 1024, fp), (size_t)(16 * 1024));

    DownloadCheck check;
    check.received = (long long)contents.size();
    CHECK(finishDownload(fp, tmp, dir.path() + "/big.sav", check));
    CHECK(dir.read("/big.sav") == contents);
}

TEST(fsutil, a_file_larger_than_the_buffer_reads_back_whole)
{
    TempDir dir;
    std::string contents;
    for (int i = 0; i < 300 * 1024; i++)
        contents += (char)(i * 7);
    dir.write("/up.sav", contents);
    FILE *fp = openForReading(dir.path() + "/up.sav");
    CHECK(fp != NULL);
    std::string out;
    char buf[16 * 1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
        out.append(buf, n);
    CHECK(ferror(fp) == 0);
    fclose(fp);
    CHECK(out == contents);
}

TEST(fsutil, a_missing_file_cannot_be_opened_for_reading)
{
    TempDir dir;
    errno = 0;
    CHECK(openForReading(dir.path() + "/none.sav") == NULL);
    CHECK_EQ(errno, ENOENT);
}
