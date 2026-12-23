#ifndef UTILS_FSUTIL_H
#define UTILS_FSUTIL_H

#include <cstdio>
#include <string>
#include <vector>

// Create every directory component of path.
void mkdirs(const std::string &path);

// Create the parent directories of a file path.
void mkparents(const std::string &filePath);

// The stdio buffer a file streamed to or from the network gets: one SD card
// write or read per 128 KiB rather than one per network chunk (16 KiB from
// libcurl).  A slow card write is time nobody reads the socket.
const size_t TRANSFER_BUFFER = 128 * 1024;

// Open a local file to upload or hash, read in TRANSFER_BUFFER pieces.
// Returns NULL with errno set, as fopen() does.
FILE *openForReading(const std::string &path);

// Open "<localPath>.3dstmp" for writing and reading back, creating parent
// directories.  Written in TRANSFER_BUFFER pieces.
// Returns NULL on failure; tmpPathOut receives the temp path.
FILE *openTempFor(const std::string &localPath, std::string &tmpPathOut);

// Move tmpPath onto localPath.  FAT (the 3DS SD card) cannot rename over an
// existing file, so the destination is parked as "<localPath>.3dsbak" first and
// restored if the swap fails.  Removes tmpPath on failure.
bool replaceLocalFile(const std::string &tmpPath, const std::string &localPath);

// The files under base, as '/'-prefixed paths relative to it, descending into
// subfolders when recursive.  Leftovers of an interrupted transfer are not
// files to sync: "<name>.3dstmp" is skipped, and so is "<name>.3dsbak" — which
// is renamed back to <name> first when <name> is missing, since that means the
// swap in replaceLocalFile() stopped halfway and the backup is the last good
// copy.  Says so when base is not there.
std::vector<std::string> listLocalFiles(const std::string &base, bool recursive);

// What a finished download is checked against before it may replace the
// local file.  received < 0 skips the size check, an empty expectedHash (or no
// hashOf) the content check.
struct DownloadCheck
{
    DownloadCheck() : received(-1), expectedSize(-1), hashOf(NULL) {}
    long long received;    // bytes the transfer handed to fwrite()
    // The size the listing gave (RemoteFileInfo::size), or -1: catches a
    // server or connection that ends the stream early without an error,
    // which received alone cannot.
    long long expectedSize;
    std::string (*hashOf)(const std::string &path);
    std::string expectedHash; // what hashOf() must return for the file
};

// Closes fp — a download's temp file from openTempFor() — and moves it onto
// localPath only when all of it reached the card: the flush and close
// succeeded, its size on the card is what was received, and its hash is the
// one the remote published.  Otherwise removes it, says why, and returns
// false, leaving the local file as it was (or absent).  A full SD card fails the last
// flush, which nothing checked before, and a truncated save replaced a good one.
bool finishDownload(FILE *fp, const std::string &tmpPath, const std::string &localPath,
                    const DownloadCheck &check);

// Byte for byte: 1 when the two files are identical, 0 when they differ, -1
// when either cannot be read (said through debugf()).
int compareFiles(const std::string &a, const std::string &b);

#endif
