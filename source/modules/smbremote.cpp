#include "smbremote.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <vector>

#include <3ds.h>

// smb2.h defines the constants and typedefs libsmb2.h uses in its prototypes,
// so it has to come first.
#include <smb2/smb2.h>
#include <smb2/libsmb2.h>

#include "../utils/cancel.h"
#include "../utils/debug.h"
#include "../utils/fsutil.h"
#include "../utils/pathutil.h"
#include "remoteparse.h"

// Read/write in chunks, clamped to what the server negotiated.
static const uint32_t SMB_CHUNK = 65536;

SmbRemote::SmbRemote(const std::string &server, const std::string &share,
                     const std::string &user, const std::string &password,
                     const std::string &domain, const std::string &basePath)
    : _server(server), _share(share), _user(user), _password(password),
      _domain(domain), _basePath(normalizeRemotePath(basePath)), _smb2(NULL),
      _connected(false), _fatalError(false), _lastActivity(0), _lastFailed(false)
{
}

SmbRemote::~SmbRemote()
{
    _closeSession(!_lastFailed);
}

std::string SmbRemote::manifestPrefix() const
{
    return "smb://" + _server + "/" + _share;
}

bool SmbRemote::hasFatalError() const { return _fatalError; }

const char *SmbRemote::_error()
{
    // libsmb2 ends some messages with a newline ("smb2_service failed with :
    // …\n"), which would split every line that quotes one.
    _lastError = smb2_get_error(_smb2);
    while (!_lastError.empty() && isspace((unsigned char)_lastError[_lastError.size() - 1]))
        _lastError.erase(_lastError.size() - 1);
    return _lastError.c_str();
}

bool SmbRemote::_openSession(std::string &error)
{
    _smb2 = smb2_init_context();
    if (!_smb2)
    {
        error = "out of memory";
        return false;
    }

    smb2_set_security_mode(_smb2, SMB2_NEGOTIATE_SIGNING_ENABLED);
    smb2_set_timeout(_smb2, 30);
    if (!_password.empty())
        smb2_set_password(_smb2, _password.c_str());
    if (!_domain.empty())
        smb2_set_domain(_smb2, _domain.c_str());

    debugf("connecting to \\\\%s\\%s as %s\n", _server.c_str(), _share.c_str(),
           _user.empty() ? "<guest>" : _user.c_str());
    int res = smb2_connect_share(_smb2, _server.c_str(), _share.c_str(),
                                 _user.empty() ? NULL : _user.c_str());
    if (res != 0)
    {
        error = _error();
        debugf("smb2_connect_share returned %d\n", res);
        _closeSession(false);
        return false;
    }

    _connected = true;
    _lastActivity = (long long)time(NULL);
    _lastFailed = false;
    return true;
}

void SmbRemote::_closeSession(bool polite)
{
    if (!_smb2)
        return;
    if (_connected && polite)
        smb2_disconnect_share(_smb2);
    smb2_destroy_context(_smb2);
    _smb2 = NULL;
    _connected = false;
}

bool SmbRemote::connect()
{
    std::string error;
    if (!_openSession(error))
    {
        printf(CONSOLE_RED "%s: cannot connect to \\\\%s\\%s" CONSOLE_RESET "\n",
               displayName().c_str(), _server.c_str(), _share.c_str());
        printf("  %s\n", error.c_str());
        printf("  Check the server address, share name,\n");
        printf("  User and Password.\n");
        _fatalError = true; // wrong host or credentials — retrying will not help
        return false;
    }
    return true;
}

bool SmbRemote::_ensureSession()
{
    if (_fatalError || !_smb2)
        return false;

    long long now = (long long)time(NULL);
    if (!smbShouldProbe(_lastActivity, now, _lastFailed))
        return true;

    int rc = smb2_echo(_smb2);
    if (rc == 0)
    {
        debugf("SMB: session still open after %lld s%s\n", now - _lastActivity,
               _lastFailed ? " and a failed request" : "");
        _lastActivity = now;
        _lastFailed = false;
        return true;
    }

    // libsmb2 cannot resume a session whose socket died, and requests may
    // still be pending in the context: start over with a fresh one.
    debugf("SMB: echo failed (%d): %s — reconnecting\n", rc, _error());
    _closeSession(false);
    std::string error;
    if (!_openSession(error))
    {
        printf(CONSOLE_RED "SMB: the connection was lost and could\n"
               "  not be reopened." CONSOLE_RESET "\n");
        printf("  %s\n", error.c_str());
        _fatalError = true; // every later request would wait out the timeout
        return false;
    }
    debugf("SMB: reconnected to \\\\%s\\%s\n", _server.c_str(), _share.c_str());
    return true;
}

void SmbRemote::_settle(bool ok)
{
    _lastActivity = (long long)time(NULL);
    _lastFailed = !ok;
}

std::string SmbRemote::_tagFor(const struct smb2_stat_64 &st)
{
    return sizeTimeTag((long long)st.smb2_size, (long long)st.smb2_mtime);
}

bool SmbRemote::_mkdirs(const std::string &dirPath)
{
    if (dirPath.empty())
        return true;

    size_t pos = 0;
    while (pos != std::string::npos)
    {
        pos = dirPath.find('/', pos + 1);
        std::string part = (pos == std::string::npos) ? dirPath : dirPath.substr(0, pos);

        struct smb2_stat_64 st = {};
        if (smb2_stat(_smb2, part.c_str(), &st) == 0)
        {
            if (st.smb2_type == SMB2_TYPE_DIRECTORY)
                continue;
            printf("SMB: %s exists but is not a directory\n", part.c_str());
            return false;
        }
        if (smb2_mkdir(_smb2, part.c_str()) != 0)
        {
            // Another sync may have created it between the stat and the mkdir.
            if (smb2_stat(_smb2, part.c_str(), &st) == 0 &&
                st.smb2_type == SMB2_TYPE_DIRECTORY)
            {
                debugf("%s already existed when creating it: %s\n", part.c_str(),
                       _error());
                continue;
            }
            printf("SMB: cannot create %s: %s\n", part.c_str(), _error());
            return false;
        }
    }
    return true;
}

std::string SmbRemote::ensureRoot(const std::string &remoteName)
{
    if (!_ensureSession())
        return "";
    std::string root = normalizeRemotePath(_basePath.empty() ? remoteName
                                                    : _basePath + "/" + remoteName);
    bool ok = _mkdirs(root);
    _settle(ok);
    return ok ? root : "";
}

std::string SmbRemote::findRoot(const std::string &remoteName)
{
    if (!_ensureSession())
        return "";
    std::string root = normalizeRemotePath(_basePath.empty() ? remoteName
                                                    : _basePath + "/" + remoteName);
    struct smb2_stat_64 st = {};
    bool found = smb2_stat(_smb2, root.c_str(), &st) == 0;
    // A missing folder and a dead session both fail here; settling as failed
    // costs one ECHO before the next request, and tells the two apart.
    _settle(found);
    if (!found)
    {
        debugf("SMB: no folder %s: %s\n", root.c_str(), _error());
        return "";
    }
    return st.smb2_type == SMB2_TYPE_DIRECTORY ? root : "";
}

bool SmbRemote::_listInto(const std::string &dirPath, const std::string &prefix,
                          std::map<std::string, RemoteFileInfo> &out)
{
    struct smb2dir *dir = smb2_opendir(_smb2, dirPath.c_str());
    if (!dir)
    {
        printf("SMB: cannot list %s: %s\n", printableName(dirPath).c_str(), _error());
        return false;
    }

    // Collect first, recurse after closing: libsmb2 keeps per-directory state
    // and nesting opendir calls would hold a handle open for every level.
    std::vector<std::string> subdirs;
    struct smb2dirent *ent;
    while ((ent = smb2_readdir(_smb2, dir)) != NULL)
    {
        std::string entryName(ent->name);
        if (entryName == "." || entryName == "..")
            continue;

        std::string childPath = dirPath.empty() ? entryName : dirPath + "/" + entryName;
        std::string childRel = prefix + "/" + entryName;

        if (ent->st.smb2_type == SMB2_TYPE_DIRECTORY)
        {
            subdirs.push_back(entryName);
        }
        else if (ent->st.smb2_type == SMB2_TYPE_FILE)
        {
            // Skip our own interrupted transfers.
            if (isTransferLeftover(childRel))
                continue;

            RemoteFileInfo info;
            info.id = childPath;
            info.relPath = childRel;
            info.tag = _tagFor(ent->st);
            info.size = (long long)ent->st.smb2_size;
            out[childRel] = info;
        }
    }
    smb2_closedir(_smb2, dir);
    debugf("\"%s\": %d subdir(s), %d file(s) so far\n", printableName(dirPath).c_str(),
           (int)subdirs.size(), (int)out.size());

    for (auto &sub : subdirs)
    {
        std::string childPath = dirPath.empty() ? sub : dirPath + "/" + sub;
        std::string childRel = prefix + "/" + sub;
        const char *why = _limits.refuse(childRel);
        if (why)
        {
            printf("SMB: %s;\n  listing stopped.\n", why);
            return false;
        }
        if (!_listInto(childPath, childRel, out))
            return false;
    }
    return true;
}

bool SmbRemote::list(const std::string &root, const ExtensionFilter &filter,
                     std::map<std::string, RemoteFileInfo> &out)
{
    (void)filter; // every file costs the same here, filtered or not
    if (!_ensureSession())
        return false;
    _limits = RemoteListLimits();
    bool ok = _listInto(root, "", out);
    _settle(ok);
    return ok;
}

bool SmbRemote::download(const RemoteFileInfo &file, const std::string &localPath)
{
    if (!_ensureSession())
        return false;
    bool ok = _download(file, localPath);
    _settle(ok);
    return ok;
}

bool SmbRemote::upload(const std::string &root, const std::string &relPath,
                       const std::string &localPath, const RemoteFileInfo *existing,
                       std::string &outTag, std::string &outId)
{
    (void)existing;
    if (!_ensureSession())
        return false;
    bool ok = _upload(root, relPath, localPath, outTag, outId);
    _settle(ok);
    return ok;
}

bool SmbRemote::_download(const RemoteFileInfo &file, const std::string &localPath)
{
    struct smb2fh *fh = smb2_open(_smb2, file.id.c_str(), O_RDONLY);
    if (!fh)
    {
        printf("SMB: cannot open %s: %s\n", file.id.c_str(), _error());
        return false;
    }

    std::string tmpPath;
    FILE *fp = openTempFor(localPath, tmpPath);
    if (!fp)
    {
        smb2_close(_smb2, fh);
        return false;
    }

    uint32_t chunk = smb2_get_max_read_size(_smb2);
    if (chunk == 0 || chunk > SMB_CHUNK)
        chunk = SMB_CHUNK;

    std::vector<uint8_t> buf(chunk);
    uint64_t offset = 0;
    bool ok = true;

    while (true)
    {
        if (transferCancelled())
        {
            ok = false; // START: the engine says so
            break;
        }
        int n = smb2_pread(_smb2, fh, &buf[0], chunk, offset);
        if (n == 0)
            break; // EOF
        if (n < 0)
        {
            printf("SMB: read failed on %s: %s\n", file.id.c_str(), _error());
            ok = false;
            break;
        }
        if (fwrite(&buf[0], 1, (size_t)n, fp) != (size_t)n)
        {
            printf("SMB: cannot write %s (SD card full?)\n", tmpPath.c_str());
            ok = false;
            break;
        }
        offset += (uint64_t)n;
    }

    smb2_close(_smb2, fh);

    if (!ok)
    {
        fclose(fp);
        debugf("download of %s stopped after %llu bytes\n", file.id.c_str(),
               (unsigned long long)offset);
        remove(tmpPath.c_str());
        return false;
    }
    DownloadCheck check;
    check.expectedSize = file.size;
    check.received = (long long)offset;
    return finishDownload(fp, tmpPath, localPath, check);
}

bool SmbRemote::_upload(const std::string &root, const std::string &relPath,
                        const std::string &localPath, std::string &outTag,
                        std::string &outId)
{
    std::string remotePath = normalizeRemotePath(root + relPath);
    size_t slash = remotePath.rfind('/');
    if (slash != std::string::npos && !_mkdirs(remotePath.substr(0, slash)))
        return false;

    FILE *fp = fopen(localPath.c_str(), "rb");
    if (!fp)
    {
        printf("SMB: cannot read %s\n", localPath.c_str());
        debugErrno("fopen", localPath);
        return false;
    }

    // Write to a temp name and swap it in, so a failed transfer never leaves a
    // truncated save on the server.
    std::string tmpRemote = remotePath + TEMP_SUFFIX;
    struct smb2fh *fh = smb2_open(_smb2, tmpRemote.c_str(), O_WRONLY | O_CREAT | O_TRUNC);
    if (!fh)
    {
        printf("SMB: cannot create %s: %s\n", tmpRemote.c_str(), _error());
        fclose(fp);
        return false;
    }

    uint32_t chunk = smb2_get_max_write_size(_smb2);
    if (chunk == 0 || chunk > SMB_CHUNK)
        chunk = SMB_CHUNK;

    std::vector<uint8_t> buf(chunk);
    uint64_t offset = 0;
    bool ok = true;
    size_t n;

    while ((n = fread(&buf[0], 1, chunk, fp)) > 0)
    {
        if (transferCancelled())
        {
            debugf("upload of %s stopped by START\n", tmpRemote.c_str());
            ok = false;
            break;
        }
        size_t written = 0;
        while (written < n)
        {
            int w = smb2_pwrite(_smb2, fh, &buf[written], (uint32_t)(n - written),
                                offset + written);
            if (w <= 0)
            {
                printf("SMB: write failed on %s: %s\n", tmpRemote.c_str(),
                       _error());
                ok = false;
                break;
            }
            written += (size_t)w;
        }
        if (!ok)
            break;
        offset += (uint64_t)written;
    }

    smb2_close(_smb2, fh);
    fclose(fp);

    if (!ok)
    {
        if (smb2_unlink(_smb2, tmpRemote.c_str()) != 0)
            debugf("could not clean up %s: %s\n", tmpRemote.c_str(),
                   _error());
        return false;
    }

    // smb2_rename() never replaces an existing target (libsmb2 sends
    // ReplaceIfExists=0), so the old file has to make room first.  It is
    // moved aside, not deleted: if the new one then cannot be renamed into
    // place, the old one goes back, and the remote keeps a good copy.  A
    // failure to move it aside is expected on a first upload (there is
    // none); the rename below reports any other.  The .3dsbak name is a
    // transfer leftover every listing skips.
    std::string backup = remotePath + BACKUP_SUFFIX;
    // A leftover from an interrupted run.  One that cannot go would make the
    // move aside, and then the rename into place, fail on every run.
    if (smb2_unlink(_smb2, backup.c_str()) != 0)
    {
        struct smb2_stat_64 leftover = {};
        if (smb2_stat(_smb2, backup.c_str(), &leftover) == 0)
        {
            printf("SMB: cannot remove the old backup\n  %s\n  (%s); remove it on the "
                   "server.\n", backup.c_str(), _error());
            smb2_unlink(_smb2, tmpRemote.c_str());
            return false;
        }
    }
    bool movedAside = smb2_rename(_smb2, remotePath.c_str(), backup.c_str()) == 0;
    if (!movedAside)
        debugf("no %s to replace: %s\n", remotePath.c_str(), _error());
    if (smb2_rename(_smb2, tmpRemote.c_str(), remotePath.c_str()) != 0)
    {
        printf("SMB: cannot rename %s into place: %s\n", tmpRemote.c_str(),
               _error());
        if (movedAside && smb2_rename(_smb2, backup.c_str(), remotePath.c_str()) != 0)
            printf("SMB: could not put the previous %s back;\n  it is at %s until "
                   "the next upload.\n", remotePath.c_str(), backup.c_str());
        if (smb2_unlink(_smb2, tmpRemote.c_str()) != 0)
            debugf("and %s is left behind: %s\n", tmpRemote.c_str(),
                   _error());
        return false;
    }
    if (movedAside && smb2_unlink(_smb2, backup.c_str()) != 0)
        debugf("could not remove %s: %s\n", backup.c_str(), _error());

    struct smb2_stat_64 st = {};
    if (smb2_stat(_smb2, remotePath.c_str(), &st) != 0)
    {
        printf("SMB: uploaded %s but cannot stat it back\n", remotePath.c_str());
        return false;
    }

    outTag = _tagFor(st);
    outId = remotePath;
    return true;
}
