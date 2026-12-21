#ifndef UI_FRONTEND_H
#define UI_FRONTEND_H

#include <string>
#include <vector>

#include "../sync/syncengine.h"

// ---------------------------------------------------------------------------
// frontend  — the 3DS side of the UI: screens, input, and the sync thread
// ---------------------------------------------------------------------------
// The log scrolls and the touch buttons answer while a sync is running, which
// a single thread cannot do: a sync spends most of its time blocked inside
// libcurl or libsmb2.  So the sync runs on a worker thread (runWorker) and the
// main thread stays in a 60 Hz loop that reads the buttons and touch screen,
// scrolls the log and redraws.  The worker never touches HID or the screens;
// it prints, sets the status line, and blocks in a prompt when it needs an
// answer — WorkerSyncUi below is the engine's view of that.
//
// stdout belongs to the frontend: everything printed, from either thread, is
// appended to the top-screen log and to the debug-log capture.
// ---------------------------------------------------------------------------
namespace frontend
{

// Graphics, stdout and input.  Call first; nothing printed before it shows.
bool init();
void exit();

// When the app was started by 3dslink, mirror everything printed to the
// host's `3dslink -s` as well, so a run can be read and kept on the computer.
// Call after socInit(); disconnectHostLog() before socExit().  Nothing happens
// when the app was launched any other way, or the host is not listening.
void connectHostLog();
void disconnectHostLog();

// What the idle screen says about the configuration, every path selected.
// fileFilter is PathFilters::describe(): "all files", ".sav .bin" or "per path".
// configIssueCount: problems found in 3DSync.ini, for the menu's header.
void setMenuInfo(bool configLoaded, const std::string &remotes, int pathCount,
                 const std::string &fileFilter, int configIssueCount);

// At startup, when 3DSync.ini has problems: every line of them, scrollable,
// on the bottom screen (count is how many problems).  True to go on to the
// menu, false to exit.  Runs on the main thread, like waitForMenu().
bool showConfigIssues(const std::vector<std::string> &lines, int count);

enum MenuChoice
{
    MENU_EXIT,
    MENU_SYNC,
    MENU_SYNC_DEBUG,
    MENU_PATHS,
    MENU_REVIEW // B: decide everything first, then transfer unattended
};

// The idle screen: A syncs, Y syncs in debug mode, X (or tapping PATHS)
// chooses paths, START exits.  Returns MENU_EXIT when the system asks the app
// to close as well.
MenuChoice waitForMenu();
// A service failed in componentsInit(): the log says which, the card says
// so, and this returns when the user presses START (or the app is closed).
void showStartFailure();

// The path picker, from the menu: one row per configured path (names as
// INIReader keys them, locals the folders on the SD card), ticked where
// selected is true.  B returns, with selected updated and the menu card
// counting the ticks.  Runs on the main thread, like waitForMenu().
void choosePaths(const std::vector<std::string> &names, const std::vector<std::string> &locals,
                 std::vector<bool> &selected);

// Run fn(arg) on the worker thread while this thread keeps the UI live, and
// return once it has finished.  If the app is closed meanwhile, the run is
// cancelled and any open prompt answered as "stop", then awaited.
void runWorker(void (*fn)(void *), void *arg);

// ---- from the worker ------------------------------------------------------

// The remote and path the running card shows.
void setActivity(const std::string &provider, const std::string &entry);

// The menu card's "last run" line.
void setLastResult(const std::string &text, bool ok);

// End of a run: true to keep its log.
bool askSaveLog(unsigned kilobytes);

// A review-first sync, once everything is decided: true to start the
// transfers.  START or B says no.
bool askStartTransfers(int downloads, int uploads);

// While on, a review-first sync's transfers run with nobody watching: the
// console does not sleep when the lid is closed (which would drop Wi-Fi), and
// the screens go dark instead until it opens.  Off restores both.
void setUnattended(bool on);

// SyncUi for one run.  Cancellation is START (or its touch button) on the UI
// thread; conflicts are asked on the bottom screen.  "For all" (L) lives here
// rather than in the engine: it is a property of how this front-end asks, not
// of the sync rules.
class WorkerSyncUi : public SyncUi
{
public:
    WorkerSyncUi();
    bool cancelRequested() override;
    void requestCancel() override;
    ConflictChoice resolveConflict(const std::string &localPath,
                                   const std::vector<std::string> &sides) override;

private:
    bool _cancelled;
    bool _announced;
    // "For all" (L): skip every later conflict, or keep this side in each one
    // it is part of.  Empty and false until the user asks for it.
    bool _applyAllSkip;
    std::string _applyAllSide;
};

} // namespace frontend

#endif
