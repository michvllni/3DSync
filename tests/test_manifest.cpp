// Manifest persistence.  Every sync decision is made against this file, so the
// round trip and the migration of older formats matter more than most things
// here: a manifest that fails to load looks exactly like a first sync, which
// raises a conflict on every file.

#include <stdio.h>
#include <stdlib.h>

#include "framework.h"

#include "../source/modules/manifest.h"

namespace
{

// A manifest path in a scratch directory, removed on destruction.
class ManifestFile
{
public:
    ManifestFile()
    {
        char templatePath[] = "/tmp/3dsync-manifest-XXXXXX";
        const char *dir = mkdtemp(templatePath);
        _dir = (dir != NULL) ? dir : "/tmp";
        _path = _dir + "/manifest.json";
    }

    ~ManifestFile()
    {
        std::string command = "rm -rf '" + _dir + "'";
        if (system(command.c_str()) != 0)
            return;
    }

    const std::string &path() const { return _path; }

    void writeRaw(const std::string &contents)
    {
        FILE *fp = fopen(_path.c_str(), "w");
        if (!fp)
            return;
        fwrite(contents.data(), 1, contents.size(), fp);
        fclose(fp);
    }

    std::string readRaw() const
    {
        FILE *fp = fopen(_path.c_str(), "rb");
        if (!fp)
            return "";
        std::string out;
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
            out.append(buf, n);
        fclose(fp);
        return out;
    }

private:
    std::string _dir;
    std::string _path;
};

ManifestEntry makeEntry(long long mtime, long long size, const std::string &tag,
                        const std::string &id)
{
    ManifestEntry entry = ManifestEntry();
    entry.localMtime = (time_t)mtime;
    entry.localSize = size;
    entry.remoteTag = tag;
    entry.remoteId = id;
    return entry;
}

} // namespace

TEST(manifest, missing_file_loads_as_empty)
{
    ManifestFile file;
    Manifest manifest(file.path());
    // A first run has no manifest, which is not an error.
    CHECK(manifest.load());
    CHECK(!manifest.has("drive|/3ds/x.sav"));
}

TEST(manifest, round_trips_an_entry)
{
    ManifestFile file;
    {
        Manifest manifest(file.path());
        manifest.set("drive|/3ds/saves/001.sav", makeEntry(1716905520, 32768, "abc123", "fileId"));
        CHECK(manifest.save());
    }

    Manifest reloaded(file.path());
    CHECK(reloaded.load());
    CHECK(reloaded.has("drive|/3ds/saves/001.sav"));

    ManifestEntry entry = reloaded.get("drive|/3ds/saves/001.sav");
    CHECK_EQ((long long)entry.localMtime, (long long)1716905520);
    CHECK_EQ(entry.localSize, (long long)32768);
    CHECK_STR_EQ(entry.remoteTag, "abc123");
    CHECK_STR_EQ(entry.remoteId, "fileId");
}

TEST(manifest, round_trips_several_remotes_for_one_path)
{
    ManifestFile file;
    {
        Manifest manifest(file.path());
        manifest.set("drive|/3ds/001.sav", makeEntry(1, 10, "md5", "driveId"));
        manifest.set("smb://nas/3ds|/3ds/001.sav", makeEntry(2, 20, "20:2", "/3ds/001.sav"));
        manifest.set("dropbox|/3ds/001.sav", makeEntry(3, 30, "hash", "rev:abc"));
        CHECK(manifest.save());
    }

    Manifest reloaded(file.path());
    CHECK(reloaded.load());
    CHECK_STR_EQ(reloaded.get("drive|/3ds/001.sav").remoteTag, "md5");
    CHECK_STR_EQ(reloaded.get("smb://nas/3ds|/3ds/001.sav").remoteTag, "20:2");
    CHECK_STR_EQ(reloaded.get("dropbox|/3ds/001.sav").remoteId, "rev:abc");
}

TEST(manifest, round_trips_a_generation)
{
    ManifestFile file;
    {
        Manifest manifest(file.path());
        ManifestEntry entry = makeEntry(5, 50, "tag", "id");
        entry.generation = 7;
        manifest.set("local|/3ds/001.sav", entry);
        CHECK(manifest.save());
    }

    Manifest reloaded(file.path());
    CHECK(reloaded.load());
    CHECK_EQ(reloaded.get("local|/3ds/001.sav").generation, (long long)7);
}

TEST(manifest, an_unnumbered_entry_is_written_as_before)
{
    // A manifest that never met the n-way engine round-trips byte for byte,
    // so going back to an older 3DSync reads exactly what it wrote.
    ManifestFile file;
    file.writeRaw("{\n  \"drive|/a.sav\": {\"mtime\": 1, \"size\": 2, \"tag\": \"t\", "
                  "\"id\": \"i\"}\n}\n");
    std::string before = file.readRaw();
    {
        Manifest manifest(file.path());
        CHECK(manifest.load());
        CHECK_EQ(manifest.get("drive|/a.sav").generation, (long long)0);
        CHECK(manifest.save());
    }
    CHECK_STR_EQ(file.readRaw(), before);
}

TEST(manifest, migrates_a_pre_provider_manifest)
{
    ManifestFile file;
    // Written before multi-provider support: a bare local path as the key and
    // the tag called "md5".  Both must still be read, and the key must gain the
    // drive prefix, or an upgrade would look like a first sync everywhere.
    file.writeRaw("{\n"
                  "  \"/3ds/Checkpoint/saves/001.sav\": "
                  "{\"mtime\": 1716905520, \"md5\": \"abc123\", \"id\": \"driveFileId\"}\n"
                  "}\n");

    Manifest manifest(file.path());
    CHECK(manifest.load());
    CHECK(manifest.has("drive|/3ds/Checkpoint/saves/001.sav"));

    ManifestEntry entry = manifest.get("drive|/3ds/Checkpoint/saves/001.sav");
    CHECK_STR_EQ(entry.remoteTag, "abc123");
    CHECK_STR_EQ(entry.remoteId, "driveFileId");
    CHECK_EQ((long long)entry.localMtime, (long long)1716905520);
    // The old format had no size; 0 means unknown.
    CHECK_EQ(entry.localSize, (long long)0);
}

TEST(manifest, prefers_tag_over_a_legacy_md5_field)
{
    ManifestFile file;
    file.writeRaw("{\"drive|/x\": {\"mtime\": 1, \"tag\": \"new\", \"md5\": \"old\"}}");
    Manifest manifest(file.path());
    CHECK(manifest.load());
    CHECK_STR_EQ(manifest.get("drive|/x").remoteTag, "new");
}

TEST(manifest, tolerates_compact_and_spaced_json)
{
    ManifestFile file;
    file.writeRaw("{\"drive|/a\":{\"mtime\":5,\"size\":6,\"tag\":\"t\",\"id\":\"i\"},"
                  "\"drive|/b\": {\"mtime\": 7, \"size\": 8, \"tag\": \"u\", \"id\": \"j\"}}");
    Manifest manifest(file.path());
    CHECK(manifest.load());
    CHECK_EQ((long long)manifest.get("drive|/a").localMtime, (long long)5);
    CHECK_EQ(manifest.get("drive|/b").localSize, (long long)8);
    CHECK_STR_EQ(manifest.get("drive|/b").remoteTag, "u");
}

TEST(manifest, escapes_and_restores_awkward_keys)
{
    ManifestFile file;
    // Backslashes and quotes cannot occur on FAT, but a corrupted or
    // hand-edited manifest can contain them and must not break parsing.
    std::string key = "drive|/3ds/od\"d\\path/001.sav";
    {
        Manifest manifest(file.path());
        manifest.set(key, makeEntry(1, 2, "t", "i"));
        CHECK(manifest.save());
    }
    Manifest reloaded(file.path());
    CHECK(reloaded.load());
    CHECK(reloaded.has(key));
}

TEST(manifest, keeps_unicode_paths_intact)
{
    ManifestFile file;
    std::string key = "drive|/3ds/Pok\xc3\xa9mon X/001.sav";
    {
        Manifest manifest(file.path());
        manifest.set(key, makeEntry(11, 22, "t", "i"));
        CHECK(manifest.save());
    }
    Manifest reloaded(file.path());
    CHECK(reloaded.load());
    CHECK(reloaded.has(key));
    CHECK_EQ(reloaded.get(key).localSize, (long long)22);
}

TEST(manifest, remove_drops_the_entry)
{
    ManifestFile file;
    Manifest manifest(file.path());
    manifest.set("drive|/x", makeEntry(1, 2, "t", "i"));
    CHECK(manifest.has("drive|/x"));
    manifest.remove("drive|/x");
    CHECK(!manifest.has("drive|/x"));
    // Removing something absent is not an error.
    manifest.remove("drive|/nothing");
}

TEST(manifest, missing_entry_reads_as_zeroes)
{
    ManifestFile file;
    Manifest manifest(file.path());
    ManifestEntry entry = manifest.get("drive|/absent");
    CHECK_EQ((long long)entry.localMtime, (long long)0);
    CHECK_EQ(entry.localSize, (long long)0);
    CHECK_STR_EQ(entry.remoteTag, "");
}

TEST(manifest, saved_file_is_valid_json_shape)
{
    ManifestFile file;
    {
        Manifest manifest(file.path());
        manifest.set("drive|/a", makeEntry(1, 2, "t", "i"));
        manifest.set("drive|/b", makeEntry(3, 4, "u", "j"));
        CHECK(manifest.save());
    }
    std::string raw = file.readRaw();
    CHECK(raw.size() > 2);
    CHECK_EQ(raw[0], '{');
    CHECK(raw.find("\"tag\": \"t\"") != std::string::npos);
    // Entries are comma separated, with no trailing comma before the brace.
    CHECK(raw.find(",\n") != std::string::npos);
    CHECK(raw.find(",\n}") == std::string::npos);
}

TEST(manifest, an_empty_manifest_saves_and_reloads)
{
    ManifestFile file;
    {
        Manifest manifest(file.path());
        CHECK(manifest.save());
    }
    Manifest reloaded(file.path());
    CHECK(reloaded.load());
    CHECK(!reloaded.has("anything"));
}

TEST(manifest, garbage_does_not_crash_the_parser)
{
    ManifestFile file;
    const char *bodies[] = {"", "{", "}", "not json at all", "{\"unterminated\": {",
                            "{\"a\": }", "[1,2,3]"};
    for (const char *body : bodies)
    {
        file.writeRaw(body);
        Manifest manifest(file.path());
        // Whatever it makes of the contents, it must return and stay usable.
        manifest.load();
        manifest.set("drive|/x", makeEntry(1, 1, "t", "i"));
        CHECK(manifest.has("drive|/x"));
    }
}

TEST(manifest, braces_and_quotes_in_values_do_not_end_an_entry)
{
    ManifestFile file;
    {
        Manifest manifest(file.path());
        // A '}' in a tag used to end the entry there and lose every later one.
        manifest.set("smb|/3ds/a}.sav", makeEntry(1, 10, "\"etag}{\"", "/a}\\b{.sav"));
        manifest.set("smb|/3ds/z.sav", makeEntry(2, 20, "z", "/z.sav"));
        CHECK(manifest.save());
    }

    Manifest reloaded(file.path());
    CHECK(reloaded.load());
    CHECK(reloaded.has("smb|/3ds/a}.sav"));
    CHECK_STR_EQ(reloaded.get("smb|/3ds/a}.sav").remoteTag, "\"etag}{\"");
    CHECK_STR_EQ(reloaded.get("smb|/3ds/a}.sav").remoteId, "/a}\\b{.sav");
    CHECK(reloaded.has("smb|/3ds/z.sav"));
    CHECK_STR_EQ(reloaded.get("smb|/3ds/z.sav").remoteTag, "z");
}

TEST(manifest, a_save_leaves_no_temp_file)
{
    ManifestFile file;
    Manifest manifest(file.path());
    manifest.set("drive|/x", makeEntry(1, 1, "t", "i"));
    CHECK(manifest.save());
    CHECK(fopen((file.path() + ".3dstmp").c_str(), "r") == NULL);
    CHECK(fopen((file.path() + ".3dsbak").c_str(), "r") == NULL);
}

TEST(manifest, an_unchanged_manifest_is_not_written_again)
{
    ManifestFile file;
    {
        Manifest manifest(file.path());
        manifest.set("drive|/x", makeEntry(1, 1, "t", "i"));
        CHECK(manifest.save());
    }
    Manifest manifest(file.path());
    CHECK(manifest.load());
    file.writeRaw("marker");
    // The engine rewrites records it only confirmed.
    manifest.set("drive|/x", makeEntry(1, 1, "t", "i"));
    CHECK(manifest.saveIfChanged());
    CHECK_STR_EQ(file.readRaw(), "marker");

    manifest.set("drive|/x", makeEntry(1, 1, "t2", "i"));
    CHECK(manifest.saveIfChanged());
    CHECK(file.readRaw().find("\"t2\"") != std::string::npos);
}

TEST(manifest, a_removal_counts_as_a_change)
{
    ManifestFile file;
    Manifest manifest(file.path());
    manifest.set("drive|/x", makeEntry(1, 1, "t", "i"));
    CHECK(manifest.save());
    file.writeRaw("marker");
    manifest.remove("drive|/nothing");
    CHECK(manifest.saveIfChanged());
    CHECK_STR_EQ(file.readRaw(), "marker");
    manifest.remove("drive|/x");
    CHECK(manifest.saveIfChanged());
    CHECK(file.readRaw().find("drive|/x") == std::string::npos);
}

// What save() leaves when cut off between parking the old manifest and moving
// the new one in: the old one as .3dsbak, the new one, already closed, as
// .3dstmp.
static void cutOffSave(const ManifestFile &file, const std::string &newer)
{
    {
        Manifest manifest(file.path());
        manifest.set("drive|/old", makeEntry(1, 1, "t", "i"));
        CHECK(manifest.save());
    }
    CHECK(rename(file.path().c_str(), (file.path() + ".3dsbak").c_str()) == 0);
    FILE *fp = fopen((file.path() + ".3dstmp").c_str(), "w");
    CHECK(fp != NULL);
    if (fp)
    {
        fwrite(newer.data(), 1, newer.size(), fp);
        fclose(fp);
    }
}

static std::string savedWith(const char *key)
{
    ManifestFile scratch;
    Manifest manifest(scratch.path());
    manifest.set(key, makeEntry(2, 2, "u", "j"));
    if (!manifest.save())
        return "";
    return scratch.readRaw();
}

static bool fileExists(const std::string &path)
{
    FILE *fp = fopen(path.c_str(), "r");
    if (fp)
        fclose(fp);
    return fp != NULL;
}

TEST(manifest, a_save_cut_short_is_recovered_from_the_new_copy)
{
    ManifestFile file;
    cutOffSave(file, savedWith("drive|/new"));
    Manifest manifest(file.path());
    CHECK(manifest.load());
    CHECK(manifest.has("drive|/new"));
    CHECK(!manifest.has("drive|/old"));
    CHECK(!fileExists(file.path() + ".3dstmp"));
    CHECK(!fileExists(file.path() + ".3dsbak"));
}

TEST(manifest, a_truncated_new_copy_falls_back_to_the_backup)
{
    ManifestFile file;
    std::string whole = savedWith("drive|/new");
    cutOffSave(file, whole.substr(0, whole.size() / 2));
    Manifest manifest(file.path());
    CHECK(manifest.load());
    CHECK(manifest.has("drive|/old"));
    CHECK(!manifest.has("drive|/new"));
    CHECK(!fileExists(file.path() + ".3dstmp"));
    CHECK(!fileExists(file.path() + ".3dsbak"));
}

TEST(manifest, a_backup_alone_is_not_brought_back)
{
    ManifestFile file;
    {
        Manifest manifest(file.path());
        manifest.set("drive|/x", makeEntry(1, 1, "t", "i"));
        CHECK(manifest.save());
    }
    // No temp file, so no save was cut off: the manifest was deleted, perhaps
    // to start afresh.
    CHECK(rename(file.path().c_str(), (file.path() + ".3dsbak").c_str()) == 0);
    Manifest manifest(file.path());
    manifest.load();
    CHECK(!manifest.has("drive|/x"));
    CHECK(fileExists(file.path() + ".3dsbak"));
}

TEST(manifest, a_stale_backup_is_retired_by_the_first_save)
{
    ManifestFile file;
    {
        Manifest manifest(file.path());
        manifest.set("drive|/x", makeEntry(1, 1, "t", "i"));
        CHECK(manifest.save());
    }
    // Deleted to start afresh, beside a stale backup.  A first save cut off
    // mid-write must not bring the old state back.
    CHECK(rename(file.path().c_str(), (file.path() + ".3dsbak").c_str()) == 0);
    Manifest manifest(file.path());
    manifest.load();
    manifest.set("drive|/y", makeEntry(2, 2, "u", "j"));
    CHECK(manifest.save());
    CHECK(!fileExists(file.path() + ".3dsbak"));
    Manifest reloaded(file.path());
    CHECK(reloaded.load());
    CHECK(reloaded.has("drive|/y"));
    CHECK(!reloaded.has("drive|/x"));
}

TEST(manifest, a_save_after_a_failed_swap_keeps_the_newer_state)
{
    ManifestFile file;
    // A swap earlier in this run could neither move its copy in nor put the
    // old one back: backup and complete new copy, no manifest.
    cutOffSave(file, savedWith("drive|/new"));
    Manifest manifest(file.path());
    manifest.set("drive|/later", makeEntry(3, 3, "v", "k"));
    CHECK(manifest.save());
    CHECK(!fileExists(file.path() + ".3dsbak"));
    CHECK(!fileExists(file.path() + ".3dstmp"));
    Manifest reloaded(file.path());
    CHECK(reloaded.load());
    CHECK(reloaded.has("drive|/later"));
}

// #59 N11, S4: the local path in a key is spelled one way, as FAT sees it.
TEST(manifest, one_file_has_one_key_whatever_its_spelling)
{
    ManifestFile file;
    Manifest manifest(file.path());
    manifest.set("smb://Host/Share|/3DS/Saves//Game/A.sav", makeEntry(1, 2, "t", "i"));
    CHECK(manifest.has("smb://Host/Share|/3ds/saves/game/a.sav"));
    CHECK(!manifest.has("smb://host/share|/3ds/saves/game/a.sav")); // the scope keeps its case
    CHECK_STR_EQ(manifestKey("local|/3ds/x/"), "local|/3ds/x");
    CHECK_STR_EQ(manifestKey("local|/"), "local|/");
    CHECK_EQ(manifest.recordsOf("/3ds/SAVES/game/a.sav").size(), (size_t)1);
    manifest.remove("smb://Host/Share|/3ds/saves/game/A.sav");
    CHECK(!manifest.has("smb://Host/Share|/3DS/Saves//Game/A.sav"));
}

TEST(manifest, keys_written_before_are_folded_on_load)
{
    ManifestFile file;
    file.writeRaw("{\n"
                  "  \"drive|/3DS/a.sav\": {\"mtime\": 1, \"size\": 2, \"tag\": \"old\", \"id\": \"i\", \"gen\": 1},\n"
                  "  \"drive|/3ds//A.sav\": {\"mtime\": 3, \"size\": 4, \"tag\": \"new\", \"id\": \"i\", \"gen\": 2}\n"
                  "}\n");
    Manifest manifest(file.path());
    CHECK(manifest.load());
    CHECK_STR_EQ(manifest.get("drive|/3ds/a.sav").remoteTag, "new");
    CHECK(manifest.saveIfChanged()); // rewritten folded
    CHECK(file.readRaw().find("/3DS/") == std::string::npos);
}

// A Paths= respelled under an older 3DSync left the old spelling's records
// behind at a higher generation; the live spelling's must win (#59 review).
TEST(manifest, folding_keeps_the_live_spelling_not_the_higher_generation)
{
    ManifestFile file;
    file.writeRaw("{\n"
                  "  \"local|/3DS/a.sav\": {\"mtime\": 100, \"size\": 2, \"tag\": \"\", \"id\": \"\", \"gen\": 5},\n"
                  "  \"drive|/3DS/a.sav\": {\"mtime\": 100, \"size\": 2, \"tag\": \"stale\", \"id\": \"i\", \"gen\": 5},\n"
                  "  \"local|/3ds/a.sav\": {\"mtime\": 200, \"size\": 2, \"tag\": \"\", \"id\": \"\", \"gen\": 2},\n"
                  "  \"drive|/3ds/a.sav\": {\"mtime\": 200, \"size\": 2, \"tag\": \"live\", \"id\": \"i\", \"gen\": 2}\n"
                  "}\n");
    Manifest manifest(file.path());
    CHECK(manifest.load());
    CHECK_EQ((long long)manifest.get("local|/3ds/a.sav").localMtime, 200LL);
    CHECK_STR_EQ(manifest.get("drive|/3ds/a.sav").remoteTag, "live");
    CHECK_EQ(manifest.get("drive|/3ds/a.sav").generation, 2LL);
}
