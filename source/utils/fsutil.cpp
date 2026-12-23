#include "fsutil.h"

#include "console.h"
#include "debug.h"
#include "pathutil.h"

#include <dirent.h>
#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <vector>

// Before any I/O on fp.  A NULL buffer lets the C library allocate it and
// free it on fclose(); without the memory it falls back to a 1 KiB buffer or
// none, which is slower but still correct.
static void useTransferBuffer(FILE *fp)
{
    if (setvbuf(fp, NULL, _IOFBF, TRANSFER_BUFFER) != 0)
        debugf("no memory for a %u KiB file buffer, writing in small pieces\n",
               (unsigned)(TRANSFER_BUFFER / 1024));
}

FILE *openForReading(const std::string &path)
{
    FILE *fp = fopen(path.c_str(), "rb");
    if (fp)
        useTransferBuffer(fp);
    return fp;
}

// EEXIST is the normal outcome for every component but the last, so only other
// errors are worth a word.  They are worth one: a write-protected or full SD
// card shows up here first, and the caller only ever sees "cannot create temp
// file" one layer up.
static void mkdirStep(const std::string &dir)
{
    if (mkdir(dir.c_str(), 0755) == 0 || errno == EEXIST)
        return;
    debugErrno("mkdir", dir);
}

void mkdirs(const std::string &path)
{
    size_t pos = 1;
    while ((pos = path.find('/', pos)) != std::string::npos)
    {
        std::string dir = path.substr(0, pos);
        mkdirStep(dir);
        pos++;
    }
    mkdirStep(path);
}

void mkparents(const std::string &filePath)
{
    size_t slash = filePath.rfind('/');
    if (slash != std::string::npos && slash > 0)
        mkdirs(filePath.substr(0, slash));
}

FILE *openTempFor(const std::string &localPath, std::string &tmpPathOut)
{
    mkparents(localPath);
    tmpPathOut = localPath + TEMP_SUFFIX;
    // A backup beside a file that is not there is stale by now: the listing
    // (or Manifest::load()) ran first and would have restored one left by a
    // cut-off swap.  Left beside this new temp file, it would look like one,
    // and a transfer cut off here would bring an old version back.
    struct stat st = {};
    std::string bakPath = localPath + BACKUP_SUFFIX;
    if (stat(localPath.c_str(), &st) != 0 && stat(bakPath.c_str(), &st) == 0 && S_ISREG(st.st_mode))
    {
        debugf("removing a stale %s\n", bakPath.c_str());
        if (remove(bakPath.c_str()) != 0)
            debugErrno("removing the stale backup", bakPath);
    }
    // Readable too: an error body a server sent instead of the file lands
    // here, and Curl::downloadedBody() reads it back (a Drive 403's reason).
    FILE *fp = fopen(tmpPathOut.c_str(), "w+b");
    if (!fp)
        printf("Cannot create temp file %s: %s\n", tmpPathOut.c_str(), strerror(errno));
    else
        useTransferBuffer(fp);
    return fp;
}

bool replaceLocalFile(const std::string &tmpPath, const std::string &localPath)
{
    std::string bakPath = localPath + BACKUP_SUFFIX;
    // Asked with stat() rather than read from rename()'s errno: the SD card's
    // devoptab passes some FS results through untranslated (0xC82047EF for a
    // missing source in Azahar), so "nothing there yet" read as a failure.
    struct stat st = {};
    bool hadExisting = false;
    if (stat(localPath.c_str(), &st) == 0)
    {
        // A backup next to its file is stale: the swap that made it finished
        // but could not remove it.  FAT's rename() never overwrites, so left
        // there it would fail this swap and every later one.
        struct stat bak = {};
        if (stat(bakPath.c_str(), &bak) == 0 && S_ISREG(bak.st_mode))
        {
            debugf("removing a stale %s\n", bakPath.c_str());
            if (remove(bakPath.c_str()) != 0)
                debugErrno("removing the stale backup", bakPath);
        }
        hadExisting = (rename(localPath.c_str(), bakPath.c_str()) == 0);
        if (!hadExisting)
            debugErrno("parking the existing file as .3dsbak", localPath);
    }

    if (rename(tmpPath.c_str(), localPath.c_str()) != 0)
    {
        printf("Rename failed for %s: %s\n", localPath.c_str(), strerror(errno));
        // Losing the backup would lose the save, so this one is loud even in a
        // quiet run.
        if (hadExisting && rename(bakPath.c_str(), localPath.c_str()) != 0)
        {
            // Keep the new copy too: a backup beside its .3dstmp is what a
            // cut-off swap looks like, which the next listing and
            // Manifest::load() know how to recover.  A backup alone they
            // take for stale and leave.
            printf("The previous version is left as %s\n", bakPath.c_str());
            return false;
        }
        remove(tmpPath.c_str());
        return false;
    }

    // A backup left behind is harmless but confusing, and it is also a sign the
    // card is refusing writes.
    if (hadExisting && remove(bakPath.c_str()) != 0)
        debugErrno("removing the backup", bakPath);
    return true;
}

// Whether one of names is a transfer into origName still in flight: the
// <name>.3dstmp of a download, or a comparison copy <name>.compare<n>.3dstmp,
// and a regular file (a folder of that name proves nothing).
static bool hasPendingTemp(const std::string &dirPath, const std::vector<std::string> &names,
                           const std::string &origName)
{
    std::string orig = asciiLower(origName);
    for (auto &n : names)
    {
        std::string lower = asciiLower(n);
        if (lower.size() <= orig.size() || lower.compare(0, orig.size(), orig) != 0 ||
            !isTempTransferName(lower))
            continue;
        std::string middle = lower.substr(orig.size(), lower.size() - orig.size() - strlen(TEMP_SUFFIX));
        bool shape = middle.empty();
        if (!shape && middle.compare(0, 8, ".compare") == 0 && middle.size() > 8)
        {
            shape = true;
            for (size_t i = 8; i < middle.size(); i++)
                shape = shape && middle[i] >= '0' && middle[i] <= '9';
        }
        struct stat st = {};
        if (shape && stat((dirPath + "/" + n).c_str(), &st) == 0 && S_ISREG(st.st_mode))
            return true;
    }
    return false;
}

static void listInto(const std::string &base, const std::string &rel, bool recursive,
                     std::vector<std::string> &out)
{
    std::string dirPath = base + rel;
    DIR *dir = opendir(dirPath.c_str());
    if (!dir)
    {
        debugErrno("opendir", dirPath);
        return;
    }

    std::vector<std::string> names;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL)
    {
        std::string name = ent->d_name;
        if (name != "." && name != "..")
            names.push_back(name);
    }
    closedir(dir);

    for (auto &name : names)
    {
        std::string childRel = rel + "/" + name;
        std::string childPath = base + childRel;
        struct stat st = {};
        if (stat(childPath.c_str(), &st) != 0)
        {
            debugErrno("stat", childPath);
            continue;
        }
        if (S_ISDIR(st.st_mode))
        {
            if (recursive)
                listInto(base, childRel, true, out);
            continue;
        }
        if (!S_ISREG(st.st_mode))
            continue;

        if (isTempTransferName(name))
        {
            debugf("skipping %s, left by an interrupted download\n", childPath.c_str());
            continue;
        }
        if (isTransferLeftover(name)) // a .3dsbak, any case
        {
            std::string origName = name.substr(0, name.size() - strlen(BACKUP_SUFFIX));
            std::string origRel = childRel.substr(0, childRel.size() - strlen(BACKUP_SUFFIX));
            std::string origPath = base + origRel;
            struct stat orig = {};
            if (stat(origPath.c_str(), &orig) == 0)
            {
                debugf("skipping %s, a leftover backup\n", childPath.c_str());
                continue;
            }
            // Only a swap cut off halfway is undone: its new version is still
            // beside it as <name>.3dstmp (or <name>.compare<n>.3dstmp).  A
            // backup alone is stale — its save was deleted since — and
            // bringing it back would push an old version to every remote.
            // Nor is a parked temp file ever a save.
            if (isTempTransferName(origName) || !hasPendingTemp(dirPath, names, origName))
            {
                debugf("skipping %s, a stale backup\n", childPath.c_str());
                continue;
            }
            if (rename(childPath.c_str(), origPath.c_str()) != 0)
            {
                debugErrno("restoring the backup", childPath);
                continue;
            }
            printf("Restored a save an interrupted download\n");
            printf("had moved aside:\n  %s\n", origPath.c_str());
            childRel = origRel;
        }
        out.push_back(childRel);
    }
}

std::vector<std::string> listLocalFiles(const std::string &base, bool recursive)
{
    std::vector<std::string> files;
    struct stat st = {};
    bool found = (stat(base.c_str(), &st) == 0);
    if (!found || !S_ISDIR(st.st_mode))
    {
        printf("Folder %s not found\n", base.c_str());
        if (!found)
            debugErrno("stat", base);
        else
            debugf("%s is a file, not a folder\n", base.c_str());
        return files;
    }
    listInto(base, "", recursive, files);
    return files;
}

bool finishDownload(FILE *fp, const std::string &tmpPath, const std::string &localPath,
                    const DownloadCheck &check)
{
    bool written = (fflush(fp) == 0 && ferror(fp) == 0);
    int writeErrno = errno;
    if (fclose(fp) != 0 && written)
    {
        written = false;
        writeErrno = errno;
    }

    const char *problem = NULL;
    if (!written)
    {
        problem = "SD card full?";
        debugf("finishing %s: %s\n", tmpPath.c_str(), strerror(writeErrno));
    }

    struct stat st = {};
    if (!problem && check.received >= 0)
    {
        if (stat(tmpPath.c_str(), &st) != 0)
        {
            problem = "not readable";
            debugErrno("stat", tmpPath);
        }
        else if ((long long)st.st_size != check.received)
        {
            problem = "incomplete";
            debugf("%s: %lld bytes received, %lld on the card\n", tmpPath.c_str(),
                   check.received, (long long)st.st_size);
        }
    }
    if (!problem && check.expectedSize >= 0 && check.received >= 0 &&
        check.received != check.expectedSize)
    {
        // Usually a file changed on the server since it was listed (the
        // next sync lists it again); else a server that ended the stream
        // early, or lists a size it does not serve.
        problem = "changed since listed?";
        debugf("%s: %lld bytes received, the listing said %lld\n", tmpPath.c_str(),
               check.received, check.expectedSize);
    }
    if (!problem && check.hashOf && check.expectedHash.empty())
        debugf("%s: the remote gave no checksum to check\n", tmpPath.c_str());

    if (!problem && check.hashOf && !check.expectedHash.empty())
    {
        std::string actual = check.hashOf(tmpPath);
        if (actual != check.expectedHash)
        {
            problem = "wrong checksum";
            debugf("%s: hash %s, the remote says %s\n", tmpPath.c_str(),
                   actual.empty() ? "(unreadable)" : actual.c_str(),
                   check.expectedHash.c_str());
        }
    }

    if (problem)
    {
        printf(CONSOLE_RED "Download not saved (%s):\n" CONSOLE_RESET, problem);
        printf("  %s\n", localPath.c_str());
        struct stat old = {};
        if (stat(localPath.c_str(), &old) == 0)
            printf("  The file on the 3DS is unchanged.\n");
        if (remove(tmpPath.c_str()) != 0)
            debugErrno("removing", tmpPath);
        return false;
    }
    return replaceLocalFile(tmpPath, localPath);
}

int compareFiles(const std::string &a, const std::string &b)
{
    FILE *fa = fopen(a.c_str(), "rb");
    if (!fa)
    {
        debugErrno("opening to compare", a);
        return -1;
    }
    FILE *fb = fopen(b.c_str(), "rb");
    if (!fb)
    {
        debugErrno("opening to compare", b);
        fclose(fa);
        return -1;
    }

    static const size_t CHUNK = 16 * 1024;
    std::vector<char> bufA(CHUNK), bufB(CHUNK);
    int result = 1;
    while (result == 1)
    {
        size_t na = fread(&bufA[0], 1, CHUNK, fa);
        size_t nb = fread(&bufB[0], 1, CHUNK, fb);
        if (na != nb || memcmp(&bufA[0], &bufB[0], na) != 0)
            result = 0;
        else if (na < CHUNK)
            break; // both ended here
    }
    if (ferror(fa) || ferror(fb))
    {
        debugf("reading %s or %s to compare failed\n", a.c_str(), b.c_str());
        result = -1;
    }
    fclose(fa);
    fclose(fb);
    return result;
}
