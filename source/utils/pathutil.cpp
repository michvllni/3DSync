#include "pathutil.h"

#include <ctype.h>
#include <string.h>

const char *TEMP_SUFFIX = ".3dstmp";
const char *BACKUP_SUFFIX = ".3dsbak";

std::string normalizeRemotePath(const std::string &path, bool leadingSlash)
{
    std::string out;
    for (size_t i = 0; i < path.size(); i++)
    {
        char c = (path[i] == '\\') ? '/' : path[i];
        // Drop a leading separator and collapse runs of them.
        if (c == '/' && (out.empty() || out[out.size() - 1] == '/'))
            continue;
        out += c;
    }
    while (!out.empty() && out[out.size() - 1] == '/')
        out.erase(out.size() - 1);

    if (leadingSlash && !out.empty())
        out = "/" + out;
    return out;
}

// Ignoring ASCII case: the SD card is FAT, where "a.3DSBAK" is "a.3dsbak".
static bool hasSuffix(const std::string &path, const char *suffix)
{
    size_t suffixLen = 0;
    while (suffix[suffixLen] != '\0')
        suffixLen++;
    if (path.size() <= suffixLen)
        return false;
    return asciiLower(path.substr(path.size() - suffixLen)) == suffix;
}

bool isTempTransferName(const std::string &path)
{
    return hasSuffix(path, TEMP_SUFFIX);
}

bool isTransferLeftover(const std::string &path)
{
    return hasSuffix(path, TEMP_SUFFIX) || hasSuffix(path, BACKUP_SUFFIX);
}

bool isSafeRelativePath(const std::string &relPath)
{
    if (relPath.size() < 2 || relPath[0] != '/')
        return false;
    size_t start = 1;
    while (start <= relPath.size())
    {
        size_t end = relPath.find('/', start);
        if (end == std::string::npos)
            end = relPath.size();
        std::string segment = relPath.substr(start, end - start);
        if (segment.empty() || segment == "." || segment == "..")
            return false;
        // FAT drops a trailing dot or space, so "x.3dsbak." would land as
        // "x.3dsbak"; and a leftover's name is never a folder on the way to
        // a save either (a folder "save.sav.3dsbak" would block its swaps).
        char last = segment[segment.size() - 1];
        if (last == '.' || last == ' ' || isTransferLeftover(segment))
            return false;
        start = end + 1;
    }
    // Nor what FAT refuses in a name: such a file could never be written,
    // and a '|' would make the name read as a manifest scope (#59 review).
    for (char c : relPath)
        if (c == '\\' || (unsigned char)c < 0x20 || c == 0x7f || strchr("<>:\"|?*", c))
            return false;
    return true;
}

std::string printableName(const std::string &name)
{
    std::string out = name;
    for (char &c : out)
        if ((unsigned char)c < 0x20 || c == 0x7f)
            c = '?';
    return out;
}

std::string printableText(const std::string &text)
{
    std::string out = text;
    for (char &c : out)
        if (((unsigned char)c < 0x20 && c != '\n') || c == 0x7f)
            c = '?';
    return out;
}

std::string asciiLower(const std::string &s)
{
    std::string out(s);
    for (char &c : out)
        c = (char)tolower((unsigned char)c);
    return out;
}

std::string normalizeLocalFolder(const std::string &path)
{
    std::string out;
    for (char c : path)
        if (!(c == '/' && !out.empty() && out[out.size() - 1] == '/'))
            out += c;
    while (out.size() > 1 && out[out.size() - 1] == '/')
        out.erase(out.size() - 1);
    return out;
}

// Whether `inner` is a folder below `outer`.
static bool isBelow(const std::string &inner, const std::string &outer)
{
    if (outer == "/")
        return inner.size() > 1 && inner[0] == '/';
    return inner.size() > outer.size() + 1 && inner.compare(0, outer.size(), outer) == 0 &&
           inner[outer.size()] == '/';
}

bool localFoldersOverlap(const std::string &a, bool aRecursive, const std::string &b,
                         bool bRecursive)
{
    std::string la = asciiLower(a), lb = asciiLower(b);
    if (la == lb)
        return true;
    return (aRecursive && isBelow(lb, la)) || (bRecursive && isBelow(la, lb));
}
