#include "remoteconfig.h"

#include "../modules/remoteparse.h"

#include <ctype.h>
#include <limits>

#include "../utils/pathutil.h"

namespace
{

struct TypeInfo
{
    RemoteType type;
    const char *section;     // INIReader's lowercased spelling
    const char *displayName; // SyncProvider::name() of the backend
};

// In connect order.
const TypeInfo TYPES[] = {{REMOTE_DROPBOX, "dropbox", "Dropbox"},
                          {REMOTE_DRIVE, "googledrive", "Drive"},
                          {REMOTE_SMB, "smb", "SMB"},
                          {REMOTE_FTP, "ftp", "FTP"},
                          {REMOTE_WEBDAV, "webdav", "WebDAV"}};

const TypeInfo *typeNamed(const std::string &section)
{
    for (const TypeInfo &t : TYPES)
        if (section == t.section)
            return &t;
    return 0;
}

std::string valueOf(const std::map<std::string, std::string> &values,
                    const std::string &section, const char *key)
{
    auto it = values.find(section + "=" + key);
    return it == values.end() ? std::string() : it->second;
}

ConfigIssue issue(const std::string &section, const std::string &brief,
                  const std::vector<std::string> &lines, bool leftOut)
{
    ConfigIssue i;
    i.section = section;
    i.brief = "[" + section + "] " + brief;
    i.lines = lines;
    i.leftOut = leftOut;
    return i;
}

// What a section lacks before a sync can try it, as an issue; false when it
// has everything.  The required keys are the ones the app has always checked.
bool missingKeys(RemoteType type, const std::map<std::string, std::string> &values,
                 const std::string &section, ConfigIssue &out)
{
    std::string brief, what;
    switch (type)
    {
    case REMOTE_DROPBOX:
    case REMOTE_DRIVE:
        if (!valueOf(values, section, "token").empty() ||
            !valueOf(values, section, "refreshtoken").empty())
            return false;
        out = issue(section, "needs a login",
                    {"A remote has no login:", "  [" + section + "]",
                     "  Log in again with the configurator", "  and copy its RefreshToken= here."},
                    true);
        return true;
    case REMOTE_SMB:
    {
        bool server = !valueOf(values, section, "server").empty();
        bool share = !valueOf(values, section, "share").empty();
        if (server && share)
            return false;
        brief = !server && !share ? "needs Server=, Share=" : (!server ? "needs Server=" : "needs Share=");
        what = !server && !share ? "  Add Server= and Share=."
                                 : (!server ? "  Add Server= (the server address)."
                                            : "  Add Share= (the share name).");
        break;
    }
    case REMOTE_FTP:
        if (!valueOf(values, section, "host").empty())
            return false;
        brief = "needs Host=";
        what = "  Add Host= (the server address).";
        break;
    case REMOTE_WEBDAV:
        if (!valueOf(values, section, "url").empty())
            return false;
        brief = "needs Url=";
        what = "  Add Url= (the WebDAV address).";
        break;
    }
    out = issue(section, brief, {"A remote is missing a setting:", "  [" + section + "]", what},
                true);
    return true;
}

// Split on commas and whitespace, like [Filter] Extensions=, lowercased.
std::set<std::string> splitNames(const std::string &list)
{
    std::set<std::string> out;
    std::string current;
    for (char c : list)
    {
        if (c == ',' || isspace((unsigned char)c))
        {
            if (!current.empty())
                out.insert(current);
            current.clear();
        }
        else
            current += (char)tolower((unsigned char)c);
    }
    if (!current.empty())
        out.insert(current);
    return out;
}

} // namespace

std::string RemoteConfig::displayName() const
{
    std::string name = "?";
    for (const TypeInfo &t : TYPES)
        if (t.type == type)
            name = t.displayName;
    return label.empty() ? name : name + " (" + label + ")";
}

bool RemoteConfig::syncs(const std::string &entryName) const
{
    return only.empty() || only.count(asciiLower(entryName)) > 0;
}

bool RemoteConfig::takesPart(const std::string &entryName, bool uploadOnly) const
{
    return syncs(entryName) && !(uploadOnly && role == ROLE_SOURCE);
}

RemoteConfigs parseRemotes(const std::map<std::string, std::string> &values,
                           const std::vector<std::string> &entryNames)
{
    RemoteConfigs result;

    // Every section that names a remote, once each.  GetValues() is sorted,
    // so "smb" comes before "smb:backup".
    std::set<std::string> sections;
    for (auto &kv : values)
    {
        size_t eq = kv.first.find('=');
        if (eq != std::string::npos)
            sections.insert(kv.first.substr(0, eq));
    }

    std::set<std::string> known;
    for (auto &name : entryNames)
        known.insert(asciiLower(name));

    std::vector<RemoteConfig> found;
    for (auto &section : sections)
    {
        size_t colon = section.find(':');
        std::string typePart = section.substr(0, colon);
        const TypeInfo *type = typeNamed(typePart);
        if (!type)
        {
            // [Paths], [Filter], [Security] and the like are not remotes, but
            // a labelled section can only have been meant as one.
            if (colon != std::string::npos)
                result.issues.push_back(issue(
                    section, "is no remote type",
                    {"Not a remote type, section left out:", "  [" + section + "]",
                     "  Use Dropbox, GoogleDrive, SMB, FTP", "  or WebDAV before the ':'."},
                    true));
            continue;
        }

        RemoteConfig remote;
        remote.type = type->type;
        remote.section = section;
        remote.label = colon == std::string::npos ? "" : section.substr(colon + 1);
        if (colon != std::string::npos && remote.label.empty())
        {
            result.issues.push_back(issue(section, "has an empty label",
                                          {"A remote label is empty, section left out:",
                                           "  [" + section + "]",
                                           "  Write a name after the ':' or drop it."},
                                          true));
            continue;
        }
        ConfigIssue missing;
        if (missingKeys(remote.type, values, section, missing))
        {
            result.issues.push_back(missing);
            continue;
        }

        std::string role = asciiLower(valueOf(values, section, "role"));
        if (role == "backup")
            remote.role = ROLE_BACKUP;
        else if (role == "source")
            remote.role = ROLE_SOURCE;
        else if (role.empty() || role == "sync")
            remote.role = ROLE_SYNC;
        else
        {
            // Not a guess at what was meant: a misspelt "backup" read as "sync"
            // would start downloading from a remote meant to only receive.
            result.issues.push_back(issue(section, "Role= is not known",
                                          {"Role= is not sync, backup or source,",
                                           "  so this remote is left out:",
                                           "  [" + section + "]"},
                                          true));
            continue;
        }

        std::string verify = asciiLower(valueOf(values, section, "verifytls"));
        bool ownTls = remote.type == REMOTE_WEBDAV || remote.type == REMOTE_FTP;
        if (verify == "false" || verify == "no" || verify == "0" || verify == "off")
        {
            if (ownTls)
                remote.tls.verify = false;
            else
                result.issues.push_back(issue(section, "VerifyTLS=false ignored",
                                              {"VerifyTLS=false is ignored in",
                                               "  [" + section + "]",
                                               "  Its certificate is always checked."},
                                              false));
        }
        else if (!verify.empty() && verify != "true" && verify != "yes" && verify != "1" &&
                 verify != "on")
            result.issues.push_back(issue(section, "VerifyTLS= unknown",
                                          {"VerifyTLS= is neither true nor false in",
                                           "  [" + section + "]",
                                           "  Certificates are checked until fixed."},
                                          false));

        std::string pinned = valueOf(values, section, "pinnedkey");
        std::string ca = valueOf(values, section, "cacert");
        if ((!pinned.empty() || !ca.empty()) && !ownTls)
        {
            std::string key = !pinned.empty() ? "PinnedKey=" : "CACert=";
            result.issues.push_back(issue(section, key + " ignored",
                                          {key + " is ignored in", "  [" + section + "]",
                                           "  Its certificate is always checked",
                                           "  against the public roots."},
                                          false));
        }
        else if (!pinned.empty() || !ca.empty())
        {
            // Left out rather than synced with the public roots or none: the
            // line says which server to trust, and guessing either way is
            // wrong — one fails every connection, the other trusts anyone.
            if (!pinned.empty() && !parsePinnedKeys(pinned, remote.tls.pinnedKeys))
            {
                result.issues.push_back(issue(section, "PinnedKey= is no SHA-256",
                                              {"PinnedKey= is not a SHA-256 hash, so",
                                               "  this remote is left out:",
                                               "  [" + section + "]",
                                               "  64 hex digits (colons allowed), or",
                                               "  sha256// and base64; commas between."},
                                              true));
                continue;
            }
            if (!ca.empty() && !parseCaCerts(ca, remote.tls.caCerts))
            {
                result.issues.push_back(issue(section, "CACert= is no certificate",
                                              {"CACert= is not a certificate, so this",
                                               "  remote is left out:",
                                               "  [" + section + "]",
                                               "  Choose the CA's file again in the",
                                               "  configurator; it writes the line."},
                                              true));
                continue;
            }
            if (!remote.tls.pinnedKeys.empty() && !remote.tls.caCerts.empty())
            {
                remote.tls.caCerts.clear();
                result.issues.push_back(issue(section, "CACert= unused",
                                              {"CACert= is not used in", "  [" + section + "]",
                                               "  because PinnedKey= decides alone."},
                                              false));
            }
            if (!remote.tls.verify)
            {
                remote.tls.verify = true;
                result.issues.push_back(issue(section, "VerifyTLS=false ignored",
                                              {"VerifyTLS=false is ignored in",
                                               "  [" + section + "]",
                                               "  because " + std::string(pinned.empty() ? "CACert=" : "PinnedKey=") +
                                                   " says what to trust."},
                                              false));
            }
        }

        std::string minTls = asciiLower(valueOf(values, section, "mintls"));
        if (!minTls.empty())
        {
            int version = minTls == "1.2" ? 12 : minTls == "1.3" ? 13 : 0;
            if (remote.type == REMOTE_SMB)
                result.issues.push_back(issue(section, "MinTLS= ignored",
                                              {"MinTLS= is ignored in", "  [" + section + "]",
                                               "  SMB does not use TLS."},
                                              false));
            else if (minTls == "1.1" || minTls == "1.0")
                // 0.9.2 allowed them for an old NAS; mbedTLS 3.6 has neither.
                result.issues.push_back(issue(section, "MinTLS=" + minTls + " not available",
                                              {"MinTLS=" + minTls + " is no longer possible",
                                               "  in [" + section + "]: 3DSync speaks",
                                               "  TLS 1.2 and 1.3 only. A server",
                                               "  without TLS 1.2 needs an update."},
                                              false));
            else if (version == 0)
                result.issues.push_back(issue(section, "MinTLS= is not known",
                                              {"MinTLS= is not 1.2 or 1.3 in",
                                               "  [" + section + "]",
                                               "  TLS 1.2 is required until fixed."},
                                              false));
            else if (!ownTls)
            {
                if (version != 12)
                    result.issues.push_back(issue(section, "MinTLS= ignored",
                                                  {"MinTLS= is ignored in", "  [" + section + "]",
                                                   "  It always requires TLS 1.2."},
                                                  false));
            }
            else
                remote.tls.minTls = version;
        }

        if (remote.type == REMOTE_FTP)
        {
            std::string tls = asciiLower(valueOf(values, section, "tls"));
            // Empty is require: with try, an attacker on the network can hide
            // the server's AUTH TLS, and the login then goes out in the clear.
            if (tls == "try")
            {
                remote.ftpTls = "try";
                // The configurator wrote TLS=try until v0.9.2, so most files
                // still say so: tell anyone with a password what it risks.
                // A truly anonymous login (no Password=) has none to lose and
                // often needs try; "ftp" with a password may be a real
                // account (ftpShouldRetryWithoutTls()).
                std::string user = valueOf(values, section, "user");
                bool hasPassword = !valueOf(values, section, "password").empty();
                if ((!user.empty() && !isAnonymousFtpUser(user)) || hasPassword)
                    result.issues.push_back(issue(section, "TLS=try can leak the password",
                                                  {"TLS=try in [" + section + "] falls back",
                                                   "  to plaintext, and someone on the",
                                                   "  network can force that to read the",
                                                   "  password. Use TLS=require unless the",
                                                   "  server has no TLS."},
                                                  false));
            }
            else if (tls == "none" || tls == "implicit")
                remote.ftpTls = tls;
            else if (tls.empty() || tls == "require" || tls == "required" || tls == "explicit")
                remote.ftpTls = "require";
            else
            {
                remote.ftpTls = "require";
                result.issues.push_back(issue(section, "TLS= is not known",
                                              {"TLS= is not none, try, require or",
                                               "  implicit in [" + section + "]",
                                               "  TLS is required until that is fixed."},
                                              false));
            }
        }

        remote.only = splitNames(valueOf(values, section, "only"));
        for (auto &name : remote.only)
            if (!known.count(name))
                result.issues.push_back(issue(section, "Only= names no path",
                                              {"Only= names a path that is not configured:",
                                               "  " + name, "  in [" + section + "]",
                                               "  Use a name from [Paths]."},
                                              false));

        if (remote.type == REMOTE_DRIVE)
        {
            // Folder.<name>= — GetValues() keys are "section=key", lowercased.
            const std::string prefix = section + "=folder.";
            for (auto it = values.lower_bound(prefix);
                 it != values.end() && it->first.compare(0, prefix.size(), prefix) == 0; ++it)
            {
                std::string name = it->first.substr(prefix.size());
                if (name.empty() || it->second.empty())
                    continue;
                if (known.count(name))
                    remote.driveFolders[name] = it->second;
                else
                    result.issues.push_back(issue(section, "Folder. names no path",
                                                  {"A Drive folder is set for a path that",
                                                   "  is not configured:", "  " + name,
                                                   "  in [" + section + "]",
                                                   "  Use a name from [Paths]."},
                                                  false));
            }
        }

        found.push_back(remote);
    }

    // Type order first; within a type the sorted section names already put
    // the unnamed one before the labelled ones.
    for (const TypeInfo &t : TYPES)
        for (auto &remote : found)
            if (remote.type == t.type)
                result.remotes.push_back(remote);
    return result;
}

std::string remoteNames(const std::vector<RemoteConfig> &remotes)
{
    std::string out;
    for (auto &remote : remotes)
        out += (out.empty() ? "" : ", ") + remote.displayName();
    return out;
}

std::string manifestScope(const RemoteConfig &remote, const std::string &providerPrefix)
{
    return remote.label.empty() ? providerPrefix : providerPrefix + "#" + remote.label;
}

const long long COMPARE_UP_TO_DEFAULT_KB = 4096;
const long long COMPARE_UP_TO_UNLIMITED = std::numeric_limits<long long>::max();

bool parseCompareUpTo(const std::string &value, long long &bytes)
{
    bytes = COMPARE_UP_TO_DEFAULT_KB * 1024;
    size_t start = value.find_first_not_of(" \t");
    if (start == std::string::npos)
        return true;
    size_t end = value.find_last_not_of(" \t") + 1;
    long long kb = 0;
    for (size_t i = start; i < end; i++)
    {
        if (!isdigit((unsigned char)value[i]) || kb > 1000000000LL)
            return false;
        kb = kb * 10 + (value[i] - '0');
    }
    bytes = kb == 0 ? COMPARE_UP_TO_UNLIMITED : kb * 1024;
    return true;
}

bool parseCompareConflicts(const std::string &value, bool &on)
{
    on = true;
    std::string v = asciiLower(value);
    size_t start = v.find_first_not_of(" \t");
    if (start == std::string::npos)
        return true;
    v = v.substr(start, v.find_last_not_of(" \t") + 1 - start);
    if (v == "false" || v == "no" || v == "0" || v == "off")
    {
        on = false;
        return true;
    }
    return v == "true" || v == "yes" || v == "1" || v == "on";
}
