#include "manifest.h"

#include "../utils/debug.h"
#include "../utils/fsutil.h"
#include "../utils/json.h"
#include "../utils/pathutil.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

Manifest::Manifest(const std::string &path) : _path(path), _dirty(false) {}

// The '}' closing the object whose contents start at pos, or npos.  Braces and
// quotes inside a string value do not count: a tag or a path holding a '}'
// used to end the entry there, and every entry after it was lost.
static size_t objectEnd(const std::string &json, size_t pos)
{
    bool inString = false;
    for (; pos < json.size(); pos++)
    {
        char c = json[pos];
        if (inString)
        {
            if (c == '\\')
                pos++;
            else if (c == '"')
                inString = false;
        }
        else if (c == '"')
            inString = true;
        else if (c == '}')
            return pos;
    }
    return std::string::npos;
}

// ---------------------------------------------------------------------------
// load()
// ---------------------------------------------------------------------------
// Parses the JSON file produced by save().  The format is:
//   {
//     "drive|/full/path/file.sav":
//         {"mtime": 1234567890, "size": 512, "tag": "abc", "id": "xyz", "gen": 3},
//     ...
//   }
// "gen" is left out while it is 0, so a manifest that never met the n-way
// engine is written back byte for byte.  An older 3DSync reading a newer file
// ignores "gen" and keeps the "local|" entries as keys it never asks for.
// Manifests written before multi-provider support used a bare local path as the
// key and called the tag "md5"; both are still read, and such keys are migrated
// to the "drive|" prefix so the first sync after an upgrade is not treated as a
// conflict on every file.
// We hand-roll the parser because no external JSON library is available.
// The parser tolerates both compact ("key":"val") and spaced ("key": "val")
// separators, matching the convention used by _extractString / GoogleDrive.
// ---------------------------------------------------------------------------
// save() writes the whole file to .3dstmp, closes it, then swaps it in
// through replaceLocalFile().  A run cut off between the two renames leaves no
// manifest: the .3dstmp beside it is then the newest complete state, and the
// .3dsbak the one before.  Without either every file would look unseen.  A
// backup with no temp file is not a cut-off save — the user may have deleted
// the manifest to start afresh — and is left alone.
static bool completeManifestFile(const std::string &path)
{
    FILE *fp = fopen(path.c_str(), "rb");
    if (!fp)
        return false;
    // save() ends every file with "}\n"; anything else stopped part way.
    char tail[2] = {0, 0};
    bool ok = fseek(fp, -2, SEEK_END) == 0 && fread(tail, 1, 2, fp) == 2;
    fclose(fp);
    return ok && tail[0] == '}' && tail[1] == '\n';
}

void Manifest::recoverInterruptedSave()
{
    struct stat st = {};
    if (stat(_path.c_str(), &st) == 0)
        return;
    std::string tmpPath = _path + TEMP_SUFFIX;
    std::string bakPath = _path + BACKUP_SUFFIX;
    if (stat(tmpPath.c_str(), &st) != 0)
        return; // a first run, or a manifest deleted on purpose
    const std::string &use = completeManifestFile(tmpPath) ? tmpPath : bakPath;
    if (rename(use.c_str(), _path.c_str()) != 0)
    {
        debugErrno("recovering the manifest", use);
        return;
    }
    printf("Recovered the sync state from a save\n"
           "that was cut short.\n");
    if (use == bakPath)
        ::remove(tmpPath.c_str());
    else if (stat(bakPath.c_str(), &st) == 0 && ::remove(bakPath.c_str()) != 0)
        debugErrno("removing", bakPath);
}

bool Manifest::load()
{
    recoverInterruptedSave();

    FILE *fp = fopen(_path.c_str(), "r");
    if (!fp)
    {
        // Normal on a first run, and indistinguishable from a card that cannot
        // be read — in which case every file will look like a first sync.
        debugErrno("opening the manifest", _path);
        return true;
    }

    std::string json;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
        json.append(buf, n);
    if (ferror(fp))
        debugErrno("reading the manifest", _path);
    fclose(fp);

    _entries.clear();
    std::vector<std::pair<std::string, ManifestEntry>> loaded;
    _dirty = false;

    size_t pos = 0;
    size_t len = json.size();

    while (pos < len)
    {
        // Find the opening quote of the next top-level key
        size_t keyStart = json.find('"', pos);
        if (keyStart == std::string::npos)
            break;

        // Find the closing quote of the key
        size_t keyEnd = keyStart + 1;
        while (keyEnd < len)
        {
            if (json[keyEnd] == '\\') { keyEnd += 2; continue; }
            if (json[keyEnd] == '"')  { break; }
            keyEnd++;
        }
        if (keyEnd >= len)
            break;

        std::string rawKey = json.substr(keyStart + 1, keyEnd - keyStart - 1);

        // Skip whitespace and the colon
        size_t after = keyEnd + 1;
        while (after < len && (json[after] == ' ' || json[after] == '\t' ||
               json[after] == '\r' || json[after] == '\n'))
            after++;
        if (after >= len || json[after] != ':')
        {
            pos = keyEnd + 1;
            continue;
        }
        after++; // skip ':'

        // Skip whitespace again
        while (after < len && (json[after] == ' ' || json[after] == '\t' ||
               json[after] == '\r' || json[after] == '\n'))
            after++;

        if (after >= len || json[after] != '{')
        {
            // Not a value object — skip (could be the outer brace or a comma)
            pos = keyEnd + 1;
            continue;
        }

        // Find the matching closing brace
        size_t objStart = after + 1;
        size_t objEnd   = objectEnd(json, objStart);
        if (objEnd == std::string::npos)
        {
            // A half-written manifest (an interrupted save, a full card) stops
            // the parse here, and every file after this point then looks
            // unseen — which means a conflict prompt on each of them.
            debugf("manifest truncated after %d entries, %d bytes in\n",
                   (int)_entries.size(), (int)objStart);
            break;
        }

        std::string valueStr = json.substr(objStart, objEnd - objStart);

        ManifestEntry entry = {};

        long long number = 0;
        if (jsonInt(valueStr, "mtime", number))
            entry.localMtime = (time_t)number;
        if (jsonInt(valueStr, "size", number))
            entry.localSize = number;
        if (jsonInt(valueStr, "gen", number))
            entry.generation = number;

        entry.remoteTag = jsonString(valueStr, "tag");
        if (entry.remoteTag.empty())
            entry.remoteTag = jsonString(valueStr, "md5"); // pre-provider format
        entry.remoteId = jsonString(valueStr, "id");

        // Keys without a provider prefix predate multi-provider support and can
        // only have come from Google Drive.
        std::string key = jsonUnescape(rawKey);
        if (key.find('|') == std::string::npos)
        {
            key = "drive|" + key;
            _dirty = true; // migrated: worth writing back
        }

        loaded.push_back(std::make_pair(key, entry));
        pos = objEnd + 1;
    }
    foldLoadedKeys(loaded);
    debugf("manifest: %d entries from %s\n", (int)_entries.size(), _path.c_str());
    return true;
}

// ---------------------------------------------------------------------------
// save()
// ---------------------------------------------------------------------------
// Written to a temp file and swapped in, so a crash, a dead battery or a full
// card leaves the previous manifest whole rather than a truncated one.
bool Manifest::save()
{
    // A swap earlier in this run that could neither move its file in nor
    // put the old one back left the pair recoverInterruptedSave() reads;
    // recovered first, so openTempFor() does not take the backup for stale.
    recoverInterruptedSave();
    std::string tmpPath;
    FILE *fp = openTempFor(_path, tmpPath);
    if (!fp)
        return false;

    fputs("{\n", fp);
    bool first = true;
    for (const auto &kv : _entries)
    {
        if (!first) fputs(",\n", fp);
        first = false;

        fprintf(fp, "  \"%s\": {\"mtime\": %lld, \"size\": %lld, \"tag\": \"%s\", \"id\": \"%s\"",
                jsonEscape(kv.first).c_str(),
                (long long)kv.second.localMtime,
                kv.second.localSize,
                jsonEscape(kv.second.remoteTag).c_str(),
                jsonEscape(kv.second.remoteId).c_str());
        if (kv.second.generation != 0)
            fprintf(fp, ", \"gen\": %lld", kv.second.generation);
        fputc('}', fp);
    }
    fputs("\n}\n", fp);

    // A card that filled up during the sync fails here; the previous manifest
    // is then still in place.
    bool ok = (fflush(fp) == 0 && ferror(fp) == 0);
    if (fclose(fp) != 0)
        ok = false;
    if (!ok)
    {
        printf("Manifest: writing %s failed: %s\n", _path.c_str(), strerror(errno));
        debugf("%d entries were not saved\n", (int)_entries.size());
        remove(tmpPath.c_str());
        return false;
    }
    if (!replaceLocalFile(tmpPath, _path))
        return false;
    _dirty = false;
    return true;
}

bool Manifest::saveIfChanged()
{
    return !_dirty || save();
}

// The local path in a key ("<scope>|<path>"), spelled one way only (#59
// N11, S4): FAT ignores case, so "/3DS/Saves/A.sav" and "/3ds/saves/a.sav"
// are one file, and "/3ds//saves/" one folder.  ASCII case only, as FAT's
// own folding on the 3DS; a path never holds a '|', which FAT refuses.
std::string manifestKey(const std::string &key)
{
    size_t bar = key.rfind('|');
    if (bar == std::string::npos)
        return key;
    std::string out = key.substr(0, bar + 1);
    for (size_t i = bar + 1; i < key.size(); i++)
    {
        char c = key[i];
        if (c == '/' && !out.empty() && out[out.size() - 1] == '/')
            continue;
        out += (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    if (out.size() > bar + 2 && out[out.size() - 1] == '/')
        out.erase(out.size() - 1);
    return out;
}

// Keys written before they were spelled one way (manifestKey()).  Two
// spellings of one file come from a Paths= whose spelling changed: the older
// one's records are orphans the engine stopped updating.  The 3DS's record
// with the newer mtime says which spelling is the live one, and every
// scope keeps its record from that same spelling, so the 3DS's and each
// remote's records stay one history.  Otherwise the higher generation wins.
void Manifest::foldLoadedKeys(const std::vector<std::pair<std::string, ManifestEntry>> &loaded)
{
    std::map<std::string, std::pair<std::string, time_t>> live; // folded path -> spelling, mtime
    for (auto &kv : loaded)
    {
        size_t bar = kv.first.rfind('|');
        if (kv.first.compare(0, bar + 1, "local|") != 0)
            continue;
        std::string path = kv.first.substr(bar + 1);
        std::string folded = manifestKey("|" + path);
        auto it = live.find(folded);
        if (it == live.end() || it->second.second < kv.second.localMtime)
            live[folded] = std::make_pair(path, kv.second.localMtime);
    }
    std::map<std::string, std::string> chosenPath; // stored key -> spelling it came from
    for (auto &kv : loaded)
    {
        std::string canonical = manifestKey(kv.first);
        if (canonical != kv.first)
            _dirty = true;
        std::string path = kv.first.substr(kv.first.rfind('|') + 1);
        auto seen = _entries.find(canonical);
        bool take = seen == _entries.end();
        if (!take)
        {
            auto l = live.find(manifestKey("|" + path));
            bool mine = l != live.end() && l->second.first == path;
            bool theirs = l != live.end() && l->second.first == chosenPath[canonical];
            take = mine != theirs ? mine : seen->second.generation < kv.second.generation;
        }
        if (take)
        {
            _entries[canonical] = kv.second;
            chosenPath[canonical] = path;
        }
    }
}

std::vector<std::pair<std::string, ManifestEntry>>
Manifest::recordsOf(const std::string &localPath) const
{
    std::vector<std::pair<std::string, ManifestEntry>> out;
    const std::string tail = manifestKey("|" + localPath);
    for (auto &e : _entries)
        if (e.first.size() > tail.size() &&
            e.first.compare(e.first.size() - tail.size(), tail.size(), tail) == 0)
            out.push_back(e);
    return out;
}

bool Manifest::has(const std::string &key) const
{
    return _entries.count(manifestKey(key)) > 0;
}

ManifestEntry Manifest::get(const std::string &key) const
{
    auto it = _entries.find(manifestKey(key));
    if (it != _entries.end()) return it->second;
    return ManifestEntry{};
}

void Manifest::set(const std::string &key, const ManifestEntry &entry)
{
    // The engine rewrites records it only confirmed, and a run that changed
    // nothing should not write the file per entry.
    const std::string k = manifestKey(key);
    auto it = _entries.find(k);
    if (it != _entries.end() && it->second.localMtime == entry.localMtime &&
        it->second.localSize == entry.localSize &&
        it->second.remoteTag == entry.remoteTag && it->second.remoteId == entry.remoteId &&
        it->second.generation == entry.generation)
        return;
    _entries[k] = entry;
    _dirty = true;
}

void Manifest::remove(const std::string &key)
{
    if (_entries.erase(manifestKey(key)) > 0)
        _dirty = true;
}

// ---------------------------------------------------------------------------
// Private helpers
// ---------------------------------------------------------------------------
