#ifndef SYNC_REMOTECONFIG_H
#define SYNC_REMOTECONFIG_H

#include <map>
#include <set>
#include <string>
#include <vector>

#include "../utils/certtrust.h"

// ---------------------------------------------------------------------------
// RemoteConfig  — which remotes 3DSync.ini configures, and how each takes part
// ---------------------------------------------------------------------------
// A remote is a section named after its type, "[SMB]", optionally with a
// label for a second one of the same type: "[SMB:Backup]".  The unnamed one
// keeps the manifest scope it always had; a labelled one gets its own (see
// manifestScope()), so two shares on one server keep separate state.
//
// Two keys apply to any remote section:
//   Role=sync|backup|source
//                     backup only ever receives: it is never the source of a
//                     change, is never asked about, and files only it holds
//                     are left alone.  source is the reverse: it is never
//                     written to, and a change made there reaches the 3DS and
//                     every other remote.  Default sync.
//   Role= anything else leaves the remote out: a misspelt "backup" must not
//                     quietly become a remote that syncs both ways.
//   VerifyTLS=false   WebDAV and FTP only: accept a server certificate that
//                     cannot be verified (a NAS with a self-signed one).
//                     Default true; Dropbox and Google Drive always verify.
//   PinnedKey=, CACert=
//                     WebDAV and FTP only: trust this key, or these CAs,
//                     instead (see utils/certtrust.h).  One that does not
//                     parse leaves the remote out; either one overrides
//                     VerifyTLS=false, and PinnedKey= alone decides when
//                     both are given.
//   MinTLS=1.2|1.1|1.0
//                     WebDAV and FTP only: the oldest TLS version accepted.
//                     Default 1.2; older ones only for a server that offers
//                     nothing newer.  Anything else is an issue and keeps 1.2,
//                     never a weaker version.  Dropbox and Google Drive
//                     always require 1.2.
//   Only=saves, gba   the [Paths]-style names this remote takes part in.
//                     Missing or empty: every one.  Commas and whitespace
//                     separate, as in [Filter] Extensions=.
//
// INIReader lowercases section and key names, so labels and the names in
// Only= are compared in lower case and shown that way.
//
// Free of INIReader and libctru: it reads the map GetValues() returns, so it
// is tested on the host.
// ---------------------------------------------------------------------------
enum RemoteType
{
    REMOTE_DROPBOX,
    REMOTE_DRIVE,
    REMOTE_SMB,
    REMOTE_FTP,
    REMOTE_WEBDAV
};

enum RemoteRole
{
    ROLE_SYNC,
    ROLE_BACKUP,
    ROLE_SOURCE
};

struct RemoteConfig
{
    RemoteType type;
    std::string section; // as INIReader keys it: "smb" or "smb:backup"
    std::string label;   // "" for the unnamed one
    RemoteRole role;
    std::set<std::string> only; // entry names; empty = every entry
    // How the server's TLS certificate is checked.  Only WebDAV and FTP can
    // change it from the public roots, or turn it off.
    TlsTrust tls;
    // FTP's TLS=, checked: "none", "try", "require" or "implicit"; "require"
    // when the line is missing (TLS=try can be stripped, see README).  An unknown
    // value is an issue and reads as "require", never as a weaker mode.
    std::string ftpTls = "require";
    // Google Drive's Folder.<name>=: the Drive folder chosen in the
    // configurator for the entry of that name (lowercased), used as its folder
    // as it is, with no lookup by name above it.  A name that is no
    // configured entry is an issue and left out.
    std::map<std::string, std::string> driveFolders;

    // "SMB", or "SMB (backup)" for a labelled one.  The name the log, the
    // conflict prompt and the summary use.
    std::string displayName() const;

    // Whether this remote takes part in the entry of that name.
    bool syncs(const std::string &entryName) const;
    // Whether it is a participant in such an entry: named by its Only=, and
    // not an upload-only entry for a source, which is never written to.  A
    // remote that is one in no entry of a run is not connected for it.
    bool takesPart(const std::string &entryName, bool uploadOnly) const;
};

// Something in a remote section the user has to fix.  Shown before a sync
// starts, so a remote that is set up wrongly never just goes missing.
struct ConfigIssue
{
    std::string section; // as INIReader keys it: "smb:enc"
    // One line for the bottom screen, at most about 40 characters:
    // "[smb:enc] needs Share=".
    std::string brief;
    // For the log: what is wrong and what to do, each line under 50
    // columns, the first unindented.
    std::vector<std::string> lines;
    // The remote is not synced at all, rather than synced with a default.
    bool leftOut;
};

struct RemoteConfigs
{
    // Configured remotes in connect order: by type (Dropbox, Drive, SMB,
    // FTP, WebDAV), the unnamed one of a type before its labelled ones.
    std::vector<RemoteConfig> remotes;
    // In section order.  A remote section missing a required key, one of an
    // unknown type behind a ':', an empty label, a bad Role=, an Only= naming
    // no configured path and a Drive Folder.<name>= naming none.
    std::vector<ConfigIssue> issues;
};

// values: INIReader::GetValues(), keyed "section=key".  entryNames: the names
// of the configured sync paths, to check Only= against.
RemoteConfigs parseRemotes(const std::map<std::string, std::string> &values,
                           const std::vector<std::string> &entryNames);

// "Dropbox, SMB (backup)" — for the menu card.
std::string remoteNames(const std::vector<RemoteConfig> &remotes);

// The manifest key prefix for a remote: the provider's own for the unnamed
// one, so nothing it synced before is forgotten, and that plus "#<label>" for
// a labelled one.  Renaming a label therefore starts its state afresh.
std::string manifestScope(const RemoteConfig &remote, const std::string &providerPrefix);

// [Sync] CompareUpTo=: the largest file, in KB, that a conflict on a remote
// without content hashes (SMB, FTP, WebDAV) is downloaded for, to check
// whether the two copies really differ.  Missing or empty is the default; 0
// is no limit, and bytes is then COMPARE_UP_TO_UNLIMITED.  False, with bytes
// left at the default, for anything but a whole number.
extern const long long COMPARE_UP_TO_DEFAULT_KB;
extern const long long COMPARE_UP_TO_UNLIMITED;
bool parseCompareUpTo(const std::string &value, long long &bytes);

// [Sync] CompareConflicts=: false turns that check off, whatever
// CompareUpTo= says, so every such conflict is asked about.  true/yes/1/on
// or false/no/0/off, any case; missing or empty is on.  False, with on left
// true, for anything else.
bool parseCompareConflicts(const std::string &value, bool &on);

#endif
