// Which remotes 3DSync.ini configures: section names with and without a label,
// Role=, Only=, and the warnings for what the user most likely got wrong.

#include "framework.h"

#include "../source/sync/remoteconfig.h"

namespace
{

// INIReader's GetValues(): "section=key", both lowercased.
typedef std::map<std::string, std::string> Values;

const std::vector<std::string> ENTRIES = {"saves", "gba"};

std::string joined(const std::vector<std::string> &lines)
{
    std::string out;
    for (auto &l : lines)
        out += l + "\n";
    return out;
}

} // namespace

TEST(remoteconfig, an_unnamed_section_is_the_remote_it_always_was)
{
    Values v = {{"smb=server", "nas"}, {"smb=share", "3ds"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.remotes.size(), (size_t)1);
    CHECK_EQ(r.remotes[0].type, REMOTE_SMB);
    CHECK_STR_EQ(r.remotes[0].section, "smb");
    CHECK_STR_EQ(r.remotes[0].label, "");
    CHECK_STR_EQ(r.remotes[0].displayName(), "SMB");
    CHECK_EQ(r.remotes[0].role, ROLE_SYNC);
    // Its manifest records are the ones it already has.
    CHECK_STR_EQ(manifestScope(r.remotes[0], "smb://nas/3ds"), "smb://nas/3ds");
    CHECK(r.issues.empty());
}

TEST(remoteconfig, a_label_makes_a_second_remote_of_the_same_type)
{
    Values v = {{"smb=server", "nas"},        {"smb=share", "3ds"},
                {"smb:enc=server", "nas"},    {"smb:enc=share", "3ds-encrypted"},
                {"smb:backup=server", "nas2"}, {"smb:backup=share", "b"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.remotes.size(), (size_t)3);
    // The unnamed one first, then the labels in order.
    CHECK_STR_EQ(r.remotes[0].displayName(), "SMB");
    CHECK_STR_EQ(r.remotes[1].displayName(), "SMB (backup)");
    CHECK_STR_EQ(r.remotes[2].displayName(), "SMB (enc)");
    // Same server, separate state.
    CHECK_STR_EQ(manifestScope(r.remotes[2], "smb://nas/3ds-encrypted"),
                 "smb://nas/3ds-encrypted#enc");
    CHECK_STR_EQ(remoteNames(r.remotes), "SMB, SMB (backup), SMB (enc)");
}

TEST(remoteconfig, every_type_is_recognised_in_connect_order)
{
    Values v = {{"webdav=url", "http://h/dav/"},
                {"ftp:x=host", "h"},
                {"smb=server", "nas"},
                {"smb=share", "s"},
                {"googledrive=refreshtoken", "t"},
                {"dropbox:work=refreshtoken", "t"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_STR_EQ(remoteNames(r.remotes), "Dropbox (work), Drive, SMB, FTP (x), WebDAV");
}

TEST(remoteconfig, an_incomplete_section_is_an_issue_naming_the_key)
{
    Values v = {{"smb:enc=server", "nas"}, {"ftp=port", "21"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK(r.remotes.empty());
    CHECK_EQ(r.issues.size(), (size_t)2);
    // Section order: "ftp" before "smb:enc".
    CHECK_STR_EQ(r.issues[0].brief, "[ftp] needs Host=");
    CHECK_STR_EQ(r.issues[1].brief, "[smb:enc] needs Share=");
    CHECK(r.issues[0].leftOut && r.issues[1].leftOut);
    CHECK(joined(r.issues[1].lines).find("Add Share=") != std::string::npos);
}

TEST(remoteconfig, each_type_names_what_it_lacks)
{
    Values v = {{"smb=user", "u"},
                {"dropbox=appkey", "k"},
                {"googledrive:b=clientid", "c"},
                {"webdav=user", "u"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.issues.size(), (size_t)4);
    std::string all;
    for (auto &i : r.issues)
        all += i.brief + "|";
    CHECK_STR_EQ(all, "[dropbox] needs a login|[googledrive:b] needs a login|"
                      "[smb] needs Server=, Share=|[webdav] needs Url=|");
}

TEST(remoteconfig, other_sections_are_not_remotes)
{
    Values v = {{"paths=saves", "/roms/saves"},
                {"filter=extensions", "sav"},
                {"security=sealcredentials", "false"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK(r.remotes.empty());
    CHECK(r.issues.empty());
}

TEST(remoteconfig, role_backup_makes_a_sink)
{
    Values v = {{"ftp:backup=host", "h"}, {"ftp:backup=role", "Backup"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.remotes[0].role, ROLE_BACKUP);
    CHECK(r.issues.empty());
}

TEST(remoteconfig, role_source_is_read_only)
{
    Values v = {{"webdav:pc=url", "https://h/"}, {"webdav:pc=role", "Source"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.remotes[0].role, ROLE_SOURCE);
    CHECK(r.issues.empty());
}

TEST(remoteconfig, an_unknown_role_leaves_the_remote_out)
{
    // A misspelt "backup" must not become a remote that syncs both ways.
    Values v = {{"ftp=host", "h"}, {"ftp=role", "bakup"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK(r.remotes.empty());
    CHECK_EQ(r.issues.size(), (size_t)1);
    CHECK(joined(r.issues[0].lines).find("[ftp]") != std::string::npos);
    CHECK(r.issues[0].leftOut);
}

TEST(remoteconfig, certificates_are_checked_unless_webdav_or_ftp_opt_out)
{
    Values v = {{"webdav=url", "https://nas/dav/"}, {"webdav=verifytls", "False"},
                {"ftp=host", "h"},
                {"dropbox=refreshtoken", "t"}, {"dropbox=verifytls", "no"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.remotes.size(), (size_t)3);
    for (auto &remote : r.remotes)
        CHECK_EQ(remote.tls.verify, remote.type != REMOTE_WEBDAV);
    // Dropbox cannot opt out, and is told so.
    CHECK_EQ(r.issues.size(), (size_t)1);
    CHECK_STR_EQ(r.issues[0].section, "dropbox");
    CHECK(!r.issues[0].leftOut);
}

TEST(remoteconfig, tls_1_2_is_required_unless_webdav_or_ftp_ask_for_1_3)
{
    Values v = {{"webdav=url", "https://nas/dav/"}, {"webdav=mintls", "1.3"},
                {"ftp=host", "h"}, {"ftp=mintls", "1.2"},
                {"smb=server", "nas"}, {"smb=share", "3ds"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.remotes.size(), (size_t)3);
    for (auto &remote : r.remotes)
        CHECK_EQ(remote.tls.minTls, remote.type == REMOTE_WEBDAV ? 13 : 12);
    CHECK(r.issues.empty());
}

TEST(remoteconfig, mintls_below_1_2_is_no_longer_possible)
{
    // 0.9.2 allowed MinTLS=1.1/1.0 for an old NAS; mbedTLS 3.6 has neither.
    const char *values[] = {"1.1", "1.0"};
    for (const char *value : values)
    {
        Values v = {{"ftp=host", "h"}, {"ftp=mintls", value}};
        RemoteConfigs r = parseRemotes(v, ENTRIES);
        CHECK_EQ(r.remotes.size(), (size_t)1);
        CHECK_EQ(r.remotes[0].tls.minTls, 12);
        CHECK_EQ(r.issues.size(), (size_t)1);
        CHECK(!r.issues[0].leftOut);
        CHECK(joined(r.issues[0].lines).find("no longer possible") != std::string::npos);
    }
}

TEST(remoteconfig, mintls_is_ignored_where_it_cannot_apply)
{
    Values v = {{"dropbox=refreshtoken", "t"}, {"dropbox=mintls", "1.0"},
                {"googledrive=refreshtoken", "t"}, {"googledrive=mintls", "1.2"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    for (auto &remote : r.remotes)
        CHECK_EQ(remote.tls.minTls, 12);
    // Told only where it would have weakened something.
    CHECK_EQ(r.issues.size(), (size_t)1);
    CHECK_STR_EQ(r.issues[0].section, "dropbox");
    CHECK(!r.issues[0].leftOut);
}

TEST(remoteconfig, mintls_in_smb_says_smb_has_no_tls)
{
    Values v = {{"smb=server", "nas"}, {"smb=share", "3ds"}, {"smb=mintls", "1.0"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.remotes.size(), (size_t)1);
    CHECK_EQ(r.issues.size(), (size_t)1);
    CHECK(joined(r.issues[0].lines).find("SMB does not use TLS") != std::string::npos);
}

TEST(remoteconfig, an_unknown_mintls_keeps_1_2)
{
    // Not read as the nearest version: "1" or "tls1.3" must not mean 1.3.
    const char *values[] = {"1", "tls1.3", "1.4", "1,3", "old"};
    for (const char *value : values)
    {
        Values v = {{"webdav=url", "https://nas/dav/"}, {"webdav=mintls", value}};
        RemoteConfigs r = parseRemotes(v, ENTRIES);
        CHECK_EQ(r.remotes.size(), (size_t)1);
        CHECK_EQ(r.remotes[0].tls.minTls, 12);
        CHECK_EQ(r.issues.size(), (size_t)1);
        CHECK(!r.issues[0].leftOut);
    }
}

TEST(remoteconfig, an_unknown_verifytls_keeps_checking)
{
    Values v = {{"webdav=url", "https://nas/dav/"}, {"webdav=verifytls", "nope"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK(r.remotes[0].tls.verify);
    CHECK_EQ(r.issues.size(), (size_t)1);
}

namespace
{
const char PIN[] = "b444c9f346c9c75a699584fe4ecc694e121c795b05621aaa0984f57c5eaafe07";
const char CA[] =
    "MIIBfTCCASOgAwIBAgIUDuaYMN3Z2l7FIDsXuwma49fNmYQwCgYIKoZIzj0EAwIwFDESMBAGA1UEAwwJ"
    "bmFzLmxvY2FsMB4XDTI2MTEwOTE5MDU0MVoXDTM2MTEwNjE5MDU0MVowFDESMBAGA1UEAwwJbmFzLmxv"
    "Y2FsMFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEgwVJmXz+c1oXyG3XyLcTJO6Ki3VU/sarBVVNTPYH"
    "HKjIMN7SzEpNlCorf64VhMBdMdlrJG4JxnrvbMrnHXZDxqNTMFEwHQYDVR0OBBYEFDW072mtvcv9p4us"
    "UqQP8JARYdUCMB8GA1UdIwQYMBaAFDW072mtvcv9p4usUqQP8JARYdUCMA8GA1UdEwEB/wQFMAMBAf8w"
    "CgYIKoZIzj0EAwIDSAAwRQIgIakhQamB3hx+eo+t1lnGs4vrb9A1vLp5+mc79bB0NzgCIQC9FWsyCKzk"
    "RqRKz5DUnw8bDGij2A41yvkh2MG66K7Ghg==";
} // namespace

TEST(remoteconfig, webdav_and_ftp_can_pin_a_key_or_bring_their_ca)
{
    Values v = {{"webdav=url", "https://nas/dav/"}, {"webdav=pinnedkey", PIN},
                {"ftp=host", "h"}, {"ftp=cacert", CA}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.remotes.size(), (size_t)2);
    CHECK(r.issues.empty());
    const RemoteConfig &ftp = r.remotes[0], &dav = r.remotes[1];
    CHECK_EQ(dav.type, REMOTE_WEBDAV);
    CHECK_EQ(dav.tls.pinnedKeys.size(), (size_t)1);
    CHECK(dav.tls.caCerts.empty());
    CHECK(dav.tls.verify);
    CHECK_EQ(ftp.tls.caCerts.size(), (size_t)1);
    CHECK(ftp.tls.pinnedKeys.empty());
}

TEST(remoteconfig, a_pin_or_ca_that_does_not_parse_leaves_the_remote_out)
{
    // Neither the public roots nor no check at all is what the line meant.
    Values v = {{"webdav=url", "https://nas/dav/"}, {"webdav=pinnedkey", "b444c9"},
                {"ftp=host", "h"}, {"ftp=cacert", "-----BEGIN CERTIFICATE-----"},
                {"ftp=verifytls", "false"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK(r.remotes.empty());
    CHECK_EQ(r.issues.size(), (size_t)2);
    for (auto &i : r.issues)
        CHECK(i.leftOut);
    CHECK_STR_EQ(r.issues[0].brief, "[ftp] CACert= is no certificate");
    CHECK_STR_EQ(r.issues[1].brief, "[webdav] PinnedKey= is no SHA-256");
}

TEST(remoteconfig, a_pin_or_ca_wins_over_verifytls_false)
{
    Values v = {{"webdav=url", "https://nas/dav/"}, {"webdav=pinnedkey", PIN},
                {"webdav=verifytls", "false"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.remotes.size(), (size_t)1);
    CHECK(r.remotes[0].tls.verify);
    CHECK_EQ(r.issues.size(), (size_t)1);
    CHECK(!r.issues[0].leftOut);
    CHECK(joined(r.issues[0].lines).find("PinnedKey=") != std::string::npos);
}

TEST(remoteconfig, with_both_the_pin_decides_and_the_ca_is_dropped)
{
    Values v = {{"ftp=host", "h"}, {"ftp=pinnedkey", PIN}, {"ftp=cacert", CA}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.remotes.size(), (size_t)1);
    CHECK_EQ(r.remotes[0].tls.pinnedKeys.size(), (size_t)1);
    CHECK(r.remotes[0].tls.caCerts.empty());
    CHECK_EQ(r.issues.size(), (size_t)1);
    CHECK_STR_EQ(r.issues[0].brief, "[ftp] CACert= unused");
}

TEST(remoteconfig, dropbox_and_drive_keep_the_public_roots)
{
    Values v = {{"dropbox=refreshtoken", "t"}, {"dropbox=pinnedkey", PIN},
                {"googledrive=refreshtoken", "t"}, {"googledrive=cacert", CA},
                {"smb=server", "nas"}, {"smb=share", "s"}, {"smb=pinnedkey", PIN}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.remotes.size(), (size_t)3);
    for (auto &remote : r.remotes)
    {
        CHECK(remote.tls.pinnedKeys.empty());
        CHECK(remote.tls.caCerts.empty());
    }
    CHECK_EQ(r.issues.size(), (size_t)3);
    for (auto &i : r.issues)
        CHECK(!i.leftOut);
}

TEST(remoteconfig, ftp_tls_try_and_none_are_kept_when_asked_for)
{
    Values v = {{"ftp=host", "h"}, {"ftp=tls", "Try"}, {"ftp:b=host", "h"}, {"ftp:b=tls", "none"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_STR_EQ(r.remotes[0].ftpTls, "try");
    CHECK_STR_EQ(r.remotes[1].ftpTls, "none");
    CHECK(r.issues.empty());
}

TEST(remoteconfig, ftp_tls_try_with_a_named_user_is_pointed_out)
{
    // What the configurator wrote before v0.9.2: kept, but not silently.
    Values v = {{"ftp=host", "h"}, {"ftp=user", "alice"}, {"ftp=tls", "try"},
                {"ftp:anon=host", "h"}, {"ftp:anon=user", "Anonymous"}, {"ftp:anon=tls", "try"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_STR_EQ(r.remotes[0].ftpTls, "try");
    CHECK_STR_EQ(r.remotes[1].ftpTls, "try");
    CHECK_EQ(r.issues.size(), (size_t)1);
    CHECK_STR_EQ(r.issues[0].section, "ftp");
    CHECK(!r.issues[0].leftOut);
}

TEST(remoteconfig, ftp_tls_try_with_ftp_and_a_password_is_pointed_out)
{
    // "ftp" with a password may be a real account, whose password stripping
    // AUTH TLS would reveal just the same.
    Values v = {{"ftp=host", "h"}, {"ftp=user", "ftp"}, {"ftp=password", "s3cret"}, {"ftp=tls", "try"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.issues.size(), (size_t)1);
}

TEST(remoteconfig, ftp_tls_is_checked_and_a_typo_requires_tls)
{
    Values v = {{"ftp=host", "h"}, {"ftp:b=host", "h"}, {"ftp:b=tls", "Explicit"},
                {"ftp:c=host", "h"}, {"ftp:c=tls", "requier"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.remotes.size(), (size_t)3);
    // No TLS= line: required, since try can be stripped.
    CHECK_STR_EQ(r.remotes[0].ftpTls, "require");
    CHECK_STR_EQ(r.remotes[1].ftpTls, "require");
    CHECK_STR_EQ(r.remotes[2].ftpTls, "require");
    CHECK_EQ(r.issues.size(), (size_t)1);
    CHECK_STR_EQ(r.issues[0].section, "ftp:c");
}

TEST(remoteconfig, only_limits_the_entries)
{
    Values v = {{"webdav=url", "u"}, {"webdav=only", "Saves"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK(r.remotes[0].syncs("saves"));
    CHECK(r.remotes[0].syncs("SAVES"));
    CHECK(!r.remotes[0].syncs("gba"));
    CHECK(r.issues.empty());
}

TEST(remoteconfig, only_splits_on_commas_and_whitespace)
{
    Values v = {{"webdav=url", "u"}, {"webdav=only", "saves,gba  saves"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.remotes[0].only.size(), (size_t)2);
    CHECK(r.remotes[0].syncs("gba"));
}

TEST(remoteconfig, an_empty_only_means_every_entry)
{
    Values v = {{"webdav=url", "u"}, {"webdav=only", ""}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK(r.remotes[0].syncs("saves"));
    CHECK(r.remotes[0].syncs("anything"));
}

TEST(remoteconfig, takes_part_leaves_a_source_out_of_upload_only_entries)
{
    // What runSync() asks before connecting: a remote that is a participant
    // in none of the run's entries is not connected at all.
    Values v = {{"webdav=url", "u"}, {"webdav=role", "source"},
                {"smb:b=server", "s"}, {"smb:b=share", "x"}, {"smb:b=role", "backup"},
                {"smb:b=only", "gba"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.remotes.size(), (size_t)2);
    const RemoteConfig &backup = r.remotes[0], &source = r.remotes[1];
    CHECK_EQ(source.role, ROLE_SOURCE);
    CHECK(source.takesPart("saves", false));
    CHECK(!source.takesPart("saves", true));
    // A backup receives an upload like anything else, within its Only=.
    CHECK(backup.takesPart("gba", true));
    CHECK(!backup.takesPart("saves", false));
}

TEST(remoteconfig, only_naming_a_missing_path_is_a_warning)
{
    Values v = {{"webdav=url", "u"}, {"webdav=only", "saves, savs"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.issues.size(), (size_t)1);
    CHECK(joined(r.issues[0].lines).find("savs") != std::string::npos);
    CHECK(!r.issues[0].leftOut);
    // The remote still syncs what it names correctly.
    CHECK(r.remotes[0].syncs("saves"));
}

TEST(remoteconfig, drive_folder_lines_name_a_path_folder)
{
    // Folder.<name>= from the configurator: the Drive folder chosen for that
    // path, by its lowercased name as INIReader keys it.
    Values v = {{"googledrive=refreshtoken", "rt"}, {"googledrive=folder.saves", "F1"},
                {"googledrive=folder.gba", ""}, {"googledrive=folder.snes", "F9"},
                {"googledrive:b=refreshtoken", "rt"}, {"googledrive:b=folder.gba", "F2"},
                {"smb=server", "s"}, {"smb=share", "x"}, {"smb=folder.saves", "F3"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.remotes.size(), (size_t)3);
    const RemoteConfig &drive = r.remotes[0], &backup = r.remotes[1], &smb = r.remotes[2];
    CHECK_EQ(drive.driveFolders.size(), (size_t)1);
    CHECK_STR_EQ(drive.driveFolders.at("saves"), "F1");
    // Each Drive remote has its own; other types ignore the key.
    CHECK_STR_EQ(backup.driveFolders.at("gba"), "F2");
    CHECK(smb.driveFolders.empty());
    // A path that is not configured is left out, and said so.
    CHECK_EQ(r.issues.size(), (size_t)1);
    CHECK_STR_EQ(r.issues[0].section, "googledrive");
    CHECK(joined(r.issues[0].lines).find("snes") != std::string::npos);
    CHECK(!r.issues[0].leftOut);
}

TEST(remoteconfig, unknown_and_empty_labelled_sections_are_issues)
{
    Values v = {{"smbx:nas=server", "nas"}, {"smb:=server", "nas"}, {"smb:=share", "s"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK(r.remotes.empty());
    CHECK_EQ(r.issues.size(), (size_t)2);
    // A remote the user meant is not syncing.
    CHECK(r.issues[0].leftOut && r.issues[1].leftOut);
}

TEST(remoteconfig, issues_fit_the_screens)
{
    Values v = {{"smbx:nas=server", "nas"},
                {"smb:=server", "nas"},
                {"smb:b=user", "u"},
                {"dropbox=appkey", "k"},
                {"webdav=user", "u"},
                {"ftp=host", "h"},
                {"ftp=only", "nothere"},
                {"ftp=tls", "maybe"},
                {"ftp=verifytls", "perhaps"},
                {"ftp:b=host", "h"},
                {"ftp:b=role", "mirror"},
                {"googledrive:b=refreshtoken", "t"},
                {"googledrive:b=verifytls", "false"}};
    RemoteConfigs r = parseRemotes(v, ENTRIES);
    CHECK_EQ(r.issues.size(), (size_t)10);
    for (auto &issue : r.issues)
    {
        // Short labels stay on one line of the bottom screen's list.
        CHECK(issue.brief.size() <= 40);
        for (size_t i = 0; i < issue.lines.size(); i++)
        {
            CHECK(issue.lines[i].size() < 50);
            // The first line starts the message, the rest are indented.
            CHECK_EQ(issue.lines[i].compare(0, 2, "  ") == 0, i > 0);
        }
    }
}
