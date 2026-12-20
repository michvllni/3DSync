#ifndef UTILS_PATHUTIL_H
#define UTILS_PATHUTIL_H

#include <string>

// Suffix used for a transfer that is still in flight, locally and remotely.
extern const char *TEMP_SUFFIX;

// Suffix replaceLocalFile() parks the previous version of a file under.
extern const char *BACKUP_SUFFIX;

// Clean a remote path: '\' becomes '/', repeated separators collapse, and
// leading and trailing separators are removed.  With leadingSlash a non-empty
// result is prefixed with '/' — Dropbox and WebDAV want "/a/b" where SMB and
// FTP want "a/b", and an empty path stays empty for every remote root.
std::string normalizeRemotePath(const std::string &path, bool leadingSlash = false);

// True if the path names one of our in-flight transfers, which listings skip.
// Both this and isTransferLeftover() ignore ASCII case, as FAT does.
bool isTempTransferName(const std::string &path);

// True for either kind of leftover 3DSync makes: an in-flight transfer
// (.3dstmp) or a parked previous version (.3dsbak).  Remote listings skip
// both: a .3dsbak arriving from a remote would be taken on the 3DS for one of
// its own backups, restored over a deleted save or block the next swap.
bool isTransferLeftover(const std::string &path);

// True if a relative path from a remote listing ("/Game/001.sav") is safe to
// append to a local folder: it starts with '/', and has no empty, "." or ".."
// segment, no backslash and no control character.  Anything else could name
// a file outside the folder it is synced into ("/../../boot.firm"), so the
// engine refuses it before deciding anything.
bool isSafeRelativePath(const std::string &relPath);

// ASCII lowercase, as INIReader keys sections and names: what Only=, [Filter]
// and Folder.<name>= compare path names in.
std::string asciiLower(const std::string &s);

// A local folder from the config without repeated or trailing slashes:
// "/3ds//saves/" is "/3ds/saves".  "/" stays "/".
std::string normalizeLocalFolder(const std::string &path);

// Whether two [Paths] entries could both pick up one file (#59 B4): the
// same folder, or one inside a recursive entry's folder.  Inside a shallow
// entry's folder is fine: it never looks in a subfolder.  Case is ignored,
// as FAT does; both normalised by normalizeLocalFolder().
bool localFoldersOverlap(const std::string &a, bool aRecursive, const std::string &b,
                         bool bRecursive);

// A name from a remote made safe to print before isSafeRelativePath() has
// passed it: control characters (ESC, newline ...) become '?', so a server
// cannot recolour the log or fake a line in it.
std::string printableName(const std::string &name);
// The same for several lines of server text (a response body, an error
// message): newlines are kept, every other control character becomes '?'.
std::string printableText(const std::string &text);

#endif
