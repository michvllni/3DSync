#ifndef MODULES_SYNCPROVIDER_H
#define MODULES_SYNCPROVIDER_H

#include <map>
#include <string>
#include <vector>

class SyncUi;       // sync/syncengine.h, which includes this header
struct SyncSummary; // the same
class ExtensionFilter; // sync/extfilter.h

// One remote file, as reported by SyncProvider::list().
struct RemoteFileInfo
{
    // Provider handle for the file: the Drive file ID, or the remote path for
    // the path-addressed backends (SMB, FTP, WebDAV).
    std::string id;
    // '/'-prefixed path relative to the sync root, e.g. "/Game/001.sav".
    std::string relPath;
    // Opaque change token.  Compared against ManifestEntry::remoteTag to decide
    // whether the remote side changed: an MD5 for Drive, an ETag for WebDAV, or
    // "<size>:<mtime>" where the server offers nothing better.
    std::string tag;
    // Bytes, or -1 when the listing did not say.  Only read where a conflict
    // is checked by comparing contents: a different size settles it without
    // a download, and a size over [Sync] CompareUpTo= skips the check.
    long long size = -1;
};

// A remote that performSync() can sync a local folder against.  Everything the
// sync engine needs is here; anything provider-specific stays in the module.
class SyncProvider
{
public:
    virtual ~SyncProvider() {}

    // Short name for log lines, e.g. "Drive" or "SMB".
    virtual const char *name() const = 0;

    // The name the user knows this remote by: "FTP (strict)" for a labelled
    // one, as the summary and the prompts show it.  main sets it from the
    // config; until then, and in the tests, it is name().
    void setDisplayName(const std::string &displayName) { _displayName = displayName; }
    std::string displayName() const
    {
        return _displayName.empty() ? std::string(name()) : _displayName;
    }

    // Whether this backend is still experimental.  Defaults to true so a newly
    // added remote warns until someone has deliberately marked it stable: the
    // 3DS prints a notice with the issue tracker URL before syncing, and the
    // docs badge it.  Every backend so far overrides it to false.
    virtual bool isExperimental() const { return true; }

    // Stable identifier for *this* remote, used to scope manifest keys so two
    // providers syncing the same local folder cannot overwrite each other's
    // state.  Include the host where one exists: "drive", "smb://nas/3ds",
    // "https://host/dav/".  Changing it for an existing remote makes the next
    // sync treat every file as unseen.
    virtual std::string manifestPrefix() const = 0;

    // Authenticate / open the connection.  Called once before any transfer.
    virtual bool connect() = 0;

    // True once an unrecoverable error occurred (bad credentials, API
    // disabled, …).  The sync loop stops and remaining entries are skipped.
    virtual bool hasFatalError() const = 0;

    // Resolve (creating if missing) the remote folder for a configured entry.
    // Returns an opaque root handle — a Drive folder ID or a remote path — or
    // "" on failure.  The handle is passed back to list() and upload().
    virtual std::string ensureRoot(const std::string &remoteName) = 0;

    // The root handle for remoteName if that folder already exists, ""
    // if it does not or the remote cannot tell; never creates anything.
    // Only asked about a name with capitals, and only needed where folder
    // names are case-sensitive: earlier versions sent a [Paths] name to the
    // remote lowercased, so an existing setup may hold "gba" where the INI
    // says "GBA" (#71).  Dropbox and Drive compare names ignoring case.
    virtual std::string findRoot(const std::string &remoteName)
    {
        (void)remoteName;
        return "";
    }

    // List every file (not folder) under root, keyed by relPath.  Files the
    // entry's filter refuses may be left out: the engine drops them anyway,
    // so this only saves work where each file costs a request (FTP's MDTM).
    virtual bool list(const std::string &root, const ExtensionFilter &filter,
                      std::map<std::string, RemoteFileInfo> &out) = 0;

    // Download file to localPath.  Must land atomically: write to a temp file
    // and swap it in, so an interrupted transfer cannot destroy a save.
    // The parent directories of localPath already exist — the engine creates
    // them — so an implementation only has to write the file.
    virtual bool download(const RemoteFileInfo &file,
                          const std::string &localPath) = 0;

    // Upload localPath to relPath under root, creating parent folders.
    // existing is the matching entry from list(), or NULL when the remote file
    // is new.  On success outTag/outId receive the new change token and handle.
    virtual bool upload(const std::string &root,
                        const std::string &relPath,
                        const std::string &localPath,
                        const RemoteFileInfo *existing,
                        std::string &outTag,
                        std::string &outId) = 0;

    // Local equivalent of a remote tag, when the two are comparable (Drive
    // returns an MD5, so a local MD5 can be checked against it).  Used only as
    // a fallback when the local mtime looks unchanged but may be stale — FAT
    // has 2-second granularity and some emulators never update it at all.
    // Return "" (the default) when the provider's tags are not derivable from
    // local file contents.
    virtual std::string localTag(const std::string &localPath)
    {
        (void)localPath;
        return "";
    }

    // Whether legacyUpload() takes over this upload-only entry, without doing
    // it: a review-first sync holds such uploads back until the review is
    // confirmed.  Must agree with legacyUpload().
    virtual bool hasLegacyUpload(const std::string &remoteName) const
    {
        (void)remoteName;
        return false;
    }

    // Upload-only entries (UploadPaths=) on a provider that shipped its own
    // one-way upload before this interface existed.  Returning false — the
    // default — makes the engine mirror the folder with performSync() instead,
    // which is manifest-aware and skips unchanged files.  Only Google Drive
    // overrides this, to keep the flat remote naming its users already have.
    // Cancellation is polled through ui between files, like performSync();
    // uploads, unchanged files and failures go into summary under label (the
    // remote's name), as the engine's own do.
    virtual bool legacyUpload(const std::string &localBase,
                              const std::string &remoteName,
                              const std::vector<std::string> &files, SyncUi &ui,
                              SyncSummary &summary, const std::string &label)
    {
        (void)localBase;
        (void)remoteName;
        (void)files;
        (void)ui;
        (void)summary;
        (void)label;
        return false;
    }

    // Server clock as an RFC 3339 or RFC 7231 string, for skew detection.
    // "" when the provider does not report one.
    virtual std::string serverTime() const { return ""; }

private:
    std::string _displayName;
};

#endif
