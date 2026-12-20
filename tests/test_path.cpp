// Remote path shapes.  Four backends used to normalise paths by hand, each
// slightly differently; these pin down the one shared helper.

#include "framework.h"

#include "../source/utils/pathutil.h"

TEST(path, strips_and_collapses_separators)
{
    CHECK_STR_EQ(normalizeRemotePath("Checkpoint/saves"), "Checkpoint/saves");
    CHECK_STR_EQ(normalizeRemotePath("/Checkpoint/saves"), "Checkpoint/saves");
    CHECK_STR_EQ(normalizeRemotePath("Checkpoint/saves/"), "Checkpoint/saves");
    CHECK_STR_EQ(normalizeRemotePath("///Checkpoint//saves///"), "Checkpoint/saves");
}

TEST(path, converts_windows_separators)
{
    // SMB shares are often configured with backslashes.
    CHECK_STR_EQ(normalizeRemotePath("\\Checkpoint\\saves"), "Checkpoint/saves");
    CHECK_STR_EQ(normalizeRemotePath("Checkpoint\\\\saves"), "Checkpoint/saves");
}

TEST(path, empty_and_root_stay_empty)
{
    // Every remote spells its own root as the empty string.
    CHECK_STR_EQ(normalizeRemotePath(""), "");
    CHECK_STR_EQ(normalizeRemotePath("/"), "");
    CHECK_STR_EQ(normalizeRemotePath("///"), "");
    CHECK_STR_EQ(normalizeRemotePath("", true), "");
    CHECK_STR_EQ(normalizeRemotePath("/", true), "");
}

TEST(path, leading_slash_is_opt_in)
{
    // Dropbox and WebDAV want "/a/b"; SMB and FTP want "a/b".
    CHECK_STR_EQ(normalizeRemotePath("a/b", true), "/a/b");
    CHECK_STR_EQ(normalizeRemotePath("/a/b/", true), "/a/b");
    CHECK_STR_EQ(normalizeRemotePath("a/b", false), "a/b");
}

TEST(path, keeps_inner_dots_and_spaces)
{
    CHECK_STR_EQ(normalizeRemotePath("/My Games/Pokémon X/001.sav", true),
                 "/My Games/Pokémon X/001.sav");
}

TEST(path, recognises_in_flight_transfers)
{
    CHECK(isTempTransferName("/Game/001.sav.3dstmp"));
    CHECK(isTempTransferName("x.3dstmp"));
    CHECK(!isTempTransferName("/Game/001.sav"));
    CHECK(!isTempTransferName("/Game/3dstmp"));
    // Exactly the suffix and nothing else is a real file called ".3dstmp".
    CHECK(!isTempTransferName(".3dstmp"));
    CHECK(!isTempTransferName(""));
}

TEST(path, accepts_ordinary_relative_paths)
{
    CHECK(isSafeRelativePath("/001.sav"));
    CHECK(isSafeRelativePath("/Game {EU}/main"));
    CHECK(isSafeRelativePath("/a..b/c.d.e"));
    CHECK(isSafeRelativePath("/\xc3\xa9t\xc3\xa9/save"));
}

TEST(path, refuses_paths_that_could_leave_the_folder)
{
    CHECK(!isSafeRelativePath("/../escaped.sav"));
    CHECK(!isSafeRelativePath("/Game/../../boot.firm"));
    CHECK(!isSafeRelativePath("/Game/.."));
    CHECK(!isSafeRelativePath("/./x"));
    CHECK(!isSafeRelativePath("//x"));
    CHECK(!isSafeRelativePath("/x/"));
    CHECK(!isSafeRelativePath("x"));
    CHECK(!isSafeRelativePath("/"));
    CHECK(!isSafeRelativePath(""));
    CHECK(!isSafeRelativePath("/a\\..\\b"));
    CHECK(!isSafeRelativePath(std::string("/a\0b", 4)));
    CHECK(!isSafeRelativePath("/a\nb"));
}

TEST(path, both_kinds_of_leftover_are_recognised)
{
    CHECK(isTransferLeftover("/a.sav.3dstmp"));
    CHECK(isTransferLeftover("/a.sav.3dsbak"));
    CHECK(!isTransferLeftover("/a.sav"));
    CHECK(!isTransferLeftover(".3dsbak"));
    CHECK(!isTempTransferName("/a.sav.3dsbak"));
}

TEST(path, leftover_suffixes_ignore_case_as_fat_does)
{
    // On the SD card "a.sav.3DSBAK" is the same name as "a.sav.3dsbak".
    CHECK(isTransferLeftover("/a.sav.3DSBAK"));
    CHECK(isTransferLeftover("/a.sav.3DsTmP"));
    CHECK(isTempTransferName("/a.sav.3DSTMP"));
    CHECK(!isTempTransferName("/a.sav.3DSBAK"));
}

TEST(path, refuses_segments_fat_would_change_or_a_swap_would_trip_on)
{
    // FAT drops a trailing dot or space: "x.3dsbak." would land as a backup.
    CHECK(!isSafeRelativePath("/x.3dsbak."));
    CHECK(!isSafeRelativePath("/Game./main"));
    CHECK(!isSafeRelativePath("/Game /main"));
    // A leftover's name, as a file or as a folder on the way to one.
    CHECK(!isSafeRelativePath("/main.3dsbak/x"));
    CHECK(!isSafeRelativePath("/main.3DSTMP"));
    CHECK(isSafeRelativePath("/Game.v2/main"));
}

TEST(path, a_remote_name_is_printed_without_control_characters)
{
    CHECK_STR_EQ(printableName("Game {EU}/main"), "Game {EU}/main");
    CHECK_STR_EQ(printableName("\x1b[31mred"), "?[31mred");
    CHECK_STR_EQ(printableName("a\nSync complete.\r"), "a?Sync complete.?");
    CHECK_STR_EQ(printableName(std::string("x\x7f") + "y"), "x?y");
    // UTF-8 is left alone.
    CHECK_STR_EQ(printableName("Pok\xc3\xa9mon"), "Pok\xc3\xa9mon");
}

TEST(path, server_text_keeps_its_lines_but_no_other_control_characters)
{
    CHECK_STR_EQ(printableText("line one\nline two"), "line one\nline two");
    CHECK_STR_EQ(printableText("<h1>\x1b[2J404</h1>\r\n"), "<h1>?[2J404</h1>?\n");
}

TEST(path, a_local_folder_is_spelled_one_way)
{
    CHECK_STR_EQ(normalizeLocalFolder("/3ds//Checkpoint/saves/"), "/3ds/Checkpoint/saves");
    CHECK_STR_EQ(normalizeLocalFolder("/"), "/");
    CHECK_STR_EQ(normalizeLocalFolder("//"), "/");
}

// #59 B4: which [Paths] entries could both pick up one file.
TEST(path, overlapping_local_folders)
{
    CHECK(localFoldersOverlap("/3ds/x", false, "/3DS/X", true));
    CHECK(localFoldersOverlap("/3ds/Checkpoint", true, "/3ds/Checkpoint/saves", true));
    CHECK(localFoldersOverlap("/3ds/Checkpoint/saves", false, "/3ds/Checkpoint", true));
    CHECK(localFoldersOverlap("/", true, "/3ds", false));
    // Inside a shallow folder: it never looks in a subfolder.
    CHECK(!localFoldersOverlap("/3ds/Checkpoint", false, "/3ds/Checkpoint/saves", true));
    // A shared prefix is not a parent.
    CHECK(!localFoldersOverlap("/3ds/save", true, "/3ds/saves", true));
}

// What FAT refuses in a name never reaches the 3DS; a '|' would also read
// as a manifest scope (#59 review).
TEST(path, names_fat_refuses_are_unsafe)
{
    const char *bad[] = {"/x|/3ds/saves/q.sav", "/a<b", "/a>b", "/a:b", "/a\"b", "/a?b", "/a*b"};
    for (const char *name : bad)
        CHECK(!isSafeRelativePath(name));
    CHECK(isSafeRelativePath("/Game/save (1).sav"));
}
