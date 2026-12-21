#include "frontend.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/iosupport.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <3ds.h>

#include "../utils/cancel.h"
#include "../utils/debug.h"
#include "canvas.h"
#include "logbuffer.h"
#include "screens.h"
#include "touchinput.h"

using namespace ui;

static_assert(K_A == KEY_A && K_B == KEY_B && K_X == KEY_X && K_Y == KEY_Y &&
                  K_L == KEY_L && K_R == KEY_R && K_START == KEY_START &&
                  K_SELECT == KEY_SELECT && K_DUP == KEY_DUP && K_DDOWN == KEY_DDOWN &&
                  K_DLEFT == KEY_DLEFT && K_DRIGHT == KEY_DRIGHT,
              "ui::Key must match libctru's KEY_* bits");
static_assert(K_LIST_ROW0 > KEY_ZR && (K_LIST_ROWS & KEY_TOUCH) == 0,
              "the conflict list's row bits must be ones libctru leaves unused");

namespace frontend
{

// ---------------------------------------------------------------------------
// State shared between the UI thread and the worker
// ---------------------------------------------------------------------------
// g_logLock guards the log; g_stateLock guards g_shared and the prompt fields.
// Neither is held while calling out, and the UI thread never prints while it
// holds one, so the two cannot deadlock against the stdout hook.
// ---------------------------------------------------------------------------
static LightLock g_logLock;
static LogBuffer g_log(LOG_COLUMNS, 3000);
static LogScroll g_scroll(LOG_ROWS);

static LightLock g_stateLock;
static BottomModel g_shared;
static int g_answer;            // prompt answer, -1 while unanswered
static LightEvent g_answered;   // signalled when g_answer is set
static bool g_cancel;           // START during a run
static bool g_closing;          // the system asked the app to close
static volatile bool g_workerDone;
static u64 g_runStarted;
static bool g_unattended;       // setUnattended(): sleep refused, lid watched
static bool g_keepAwake;        // frame(): sleep refused while a sync works
static void setBacklights(bool on);
static bool g_lidClosed;        // as last seen while unattended
static bool g_ptmuOpen;         // ptm:u, open only while unattended

static Canvas *g_top;
static Canvas *g_bottom;
static TouchInput g_touch;

// ---------------------------------------------------------------------------
// stdout
// ---------------------------------------------------------------------------
// The 3dslink mirror, under g_logLock like the log.  libctru's own
// link3dsStdio() would dup2 the socket over stdout and take it away from the
// on-screen log, so the socket is fed from logWrite() instead.  It is
// non-blocking: the UI thread takes g_logLock to draw, and a host that stops
// reading must not freeze the screen.  What does not fit is dropped and
// counted, and a dead connection is closed; both are reported by
// disconnectHostLog(), as logWrite() cannot print.
static int g_hostSock = -1;
static size_t g_hostDropped;
static int g_hostErrno;

static void sendToHost(const char *ptr, size_t len)
{
    while (len > 0)
    {
        ssize_t n = send(g_hostSock, ptr, len, 0);
        if (n > 0)
        {
            ptr += n;
            len -= (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        {
            g_hostDropped += len;
            return;
        }
        g_hostErrno = n < 0 ? errno : 0;
        g_hostDropped += len;
        close(g_hostSock);
        g_hostSock = -1;
        return;
    }
}

static ssize_t logWrite(struct _reent *r, void *fd, const char *ptr, size_t len)
{
    (void)r;
    (void)fd;
    LightLock_Lock(&g_logLock);
    g_log.append(ptr, len);
    debugLogAppend(ptr, len);
    if (g_hostSock >= 0)
        sendToHost(ptr, len);
    LightLock_Unlock(&g_logLock);
    return (ssize_t)len;
}

void connectHostLog()
{
    if (__3dslink_host.s_addr == 0)
        return; // not started by 3dslink
    int sock = link3dsConnectToHost(false, false);
    if (sock < 0)
    {
        debugf("3dslink: no log server on the host (%d);\n"
               "  start 3dslink with -s to receive the log\n",
               sock);
        return;
    }
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0)
    {
        // Blocking would let a stalled host freeze the screen: go without.
        debugf("3dslink: cannot make the log socket non-blocking: %s\n",
               strerror(errno));
        close(sock);
        return;
    }
    LightLock_Lock(&g_logLock);
    g_hostSock = sock;
    LightLock_Unlock(&g_logLock);
    printf("Log mirrored to the 3dslink host.\n");
}

void disconnectHostLog()
{
    LightLock_Lock(&g_logLock);
    int sock = g_hostSock;
    g_hostSock = -1;
    size_t dropped = g_hostDropped;
    int err = g_hostErrno;
    LightLock_Unlock(&g_logLock);
    if (sock >= 0)
        close(sock);
    if (dropped > 0)
        debugf("3dslink: %u bytes of the log did not reach the host%s%s\n",
               (unsigned)dropped, err ? ": " : "", err ? strerror(err) : "");
}

static devoptab_t g_logDevoptab;

static void installStdout()
{
    memset(&g_logDevoptab, 0, sizeof(g_logDevoptab));
    g_logDevoptab.name = "con";
    g_logDevoptab.write_r = logWrite;
    devoptab_list[STD_OUT] = &g_logDevoptab;
    devoptab_list[STD_ERR] = &g_logDevoptab;
    // Unbuffered, as libctru's console is: a line printed just before a long
    // network call should be on screen during it, not after.
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------
// The canvases are landscape and row-major; the framebuffers are the panels'
// native portrait orientation, one column of the picture per 240-pixel run,
// bottom row first.  Copied in 16-row bands so both sides stay in cache.
static void present(const Canvas &c, gfxScreen_t screen)
{
    u16 fbW = 0, fbH = 0;
    u16 *fb = (u16 *)gfxGetFramebuffer(screen, GFX_LEFT, &fbW, &fbH);
    const int W = c.width(), H = c.height();
    const Color *px = c.pixels();
    for (int band = 0; band < H; band += 16)
        for (int x = 0; x < W; x++)
        {
            u16 *col = fb + x * H + (H - 1 - band);
            const Color *src = px + band * W + x;
            for (int y = band; y < band + 16 && y < H; y++, src += W)
                *col-- = *src;
        }
    GSPGPU_FlushDataCache(fb, W * H * sizeof(u16));
    gfxScreenSwapBuffers(screen, false);
}

static uint32_t g_frame;
static uint32_t g_drawnRevision = ~0u;
static size_t g_drawnTop = ~(size_t)0;
static bool g_drawnFollow, g_drawnBusy, g_drawnDebug;
static std::string g_drawnBottom;

// Everything the bottom screen shows, as one comparable string: redrawing
// costs a few milliseconds, comparing this costs nothing.
static std::string signature(const BottomModel &m)
{
    char buf[256];
    snprintf(buf, sizeof(buf), "%d|%d|%d|%d|%d|%u|%u|%d|%d|%d|%d|%d|%u|%lx|%u|%u|%u|%d|%d|%d|%d|%d|%u",
             m.mode,
             m.debugRun, m.starting * 2 + m.startFailed, m.configLoaded, m.pathCount, m.elapsedSeconds, m.spinnerFrame,
             m.cancelling, m.unattended, m.reviewDownloads, m.reviewUploads, m.applyToAll,
             m.logKilobytes,
             (unsigned long)m.heldKeys, (unsigned)m.logFirst, (unsigned)m.logEnd,
             (unsigned)m.logTop, m.lastResultOk, m.logVisible, m.conflictPick,
             m.configIssueCount, m.configScroll,
             // The problem lines are set once at startup and never change
             // while shown, so their count stands in for them.
             (unsigned)m.configIssueLines.size());
    std::string sides;
    for (auto &side : m.conflictSides)
        sides += side + "|";
    // The picker's names are set when it opens and never change while shown,
    // like the problem lines; the ticks and the highlight do.
    char paths[48];
    snprintf(paths, sizeof(paths), "%d|%d|%u|", m.pathSelected, m.pathPick,
             (unsigned)m.pathNames.size());
    std::string ticks;
    for (bool on : m.pathOn)
        ticks += on ? '1' : '0';
    return std::string(buf) + m.remotes + "|" + m.lastResult + "|" + m.provider + "|" +
           m.entry + "|" + m.conflictPath + "|" + m.fileFilter + "|" + sides + paths + ticks;
}

static void redraw(const BottomModel &m, const std::vector<Button> &buttons)
{
    LightLock_Lock(&g_logLock);
    TopModel tm;
    tm.debugRun = m.debugRun;
    tm.busy = m.mode != SCREEN_MENU;
    bool topDirty = g_log.revision() != g_drawnRevision || g_scroll.top() != g_drawnTop ||
                    g_scroll.following() != g_drawnFollow || tm.busy != g_drawnBusy ||
                    tm.debugRun != g_drawnDebug;
    if (topDirty)
    {
        drawTop(*g_top, tm, g_log, g_scroll);
        g_drawnRevision = g_log.revision();
        g_drawnTop = g_scroll.top();
        g_drawnFollow = g_scroll.following();
        g_drawnBusy = tm.busy;
        g_drawnDebug = tm.debugRun;
    }
    LightLock_Unlock(&g_logLock);
    if (topDirty)
        present(*g_top, GFX_TOP);

    std::string sig = signature(m);
    if (sig != g_drawnBottom)
    {
        drawBottom(*g_bottom, m, buttons);
        present(*g_bottom, GFX_BOTTOM);
        g_drawnBottom = sig;
    }
}

// ---------------------------------------------------------------------------
// One UI frame
// ---------------------------------------------------------------------------
// Reads the buttons and the touch screen, scrolls the log, redraws what
// changed and waits for the next VBlank.  Returns the keys pressed this frame
// — physical or touched, they are the same bits — minus the scroll keys,
// which are handled here in every mode.  False when the app must close.
static const u32 SCROLL_KEYS = KEY_DUP | KEY_DDOWN | KEY_DLEFT | KEY_DRIGHT;
static float g_circleCarry;
static ScreenMode g_lastMode = SCREEN_MENU;

static void watchLid(bool unattended);

static bool frame(u32 &pressed)
{
    pressed = 0;
    if (!aptMainLoop())
        return false;
    g_frame++;

    hidScanInput();
    u32 down = hidKeysDown(), held = hidKeysHeld(), repeat = hidKeysDownRepeat();
    touchPosition touch;
    hidTouchRead(&touch);

    LightLock_Lock(&g_stateLock);
    if (g_shared.mode == SCREEN_RUNNING || g_shared.mode == SCREEN_CONFLICT)
    {
        g_shared.elapsedSeconds = (unsigned)((osGetTime() - g_runStarted) / 1000);
        g_shared.spinnerFrame = g_frame / 6;
    }
    BottomModel m = g_shared;
    LightLock_Unlock(&g_stateLock);
    // While a sync is working, closing the lid must not sleep the console:
    // sleep drops Wi-Fi under the open connections (#62 S9).  The screens go
    // dark instead.  At a question (conflict, review, save the log) and once
    // the run is over, sleep is allowed again, and libctru puts a console
    // whose lid is already shut to sleep right then: a run waiting for an
    // answer never keeps a closed console awake.
    bool keepAwake = m.unattended || m.mode == SCREEN_RUNNING;
    if (keepAwake != g_keepAwake)
    {
        g_keepAwake = keepAwake;
        if (!keepAwake)
            watchLid(false); // screens lit again before a possible sleep
        aptSetSleepAllowed(!keepAwake);
    }
    // A few times a second is plenty for a lid, and it is a service call.
    if (g_frame % 15 == 0 || !keepAwake)
        watchLid(keepAwake);

    // The buttons are rebuilt every frame; a touch that began on a button of
    // another screen must not land on whatever took its place.
    if (m.mode != g_lastMode)
        g_touch.cancel();
    g_lastMode = m.mode;
    std::vector<Button> buttons = bottomButtons(m);
    TouchResult t = g_touch.update((held & KEY_TOUCH) != 0, touch.px, touch.py, buttons);

    // The log scrolls in every mode: D-pad Up/Down a row (repeating while
    // held), Left/Right a page, the circle pad smoothly, and the touch strip.
    // The one exception is a conflict, whose list of sides takes the D-pad's
    // Up/Down; the strip, Left/Right and the circle pad still scroll the log
    // there.
    u32 listKeys = conflictUsesList(m) ? (repeat & (KEY_DUP | KEY_DDOWN)) : 0;
    u32 scrollKeys = ((repeat & ~listKeys) | t.pressed) & SCROLL_KEYS;
    long rows = 0, page = m.mode == SCREEN_PATHS ? PATH_LIST_ROWS : LOG_ROWS - 1;
    if (scrollKeys & KEY_DUP)
        rows -= 1;
    if (scrollKeys & KEY_DDOWN)
        rows += 1;
    if (scrollKeys & KEY_DLEFT)
        rows -= page;
    if (scrollKeys & KEY_DRIGHT)
        rows += page;
    circlePosition circle;
    hidCircleRead(&circle);
    if (circle.dy > 30 || circle.dy < -30)
    {
        // Up to about 30 rows a second at full tilt; the dead zone keeps a
        // resting thumb from creeping the log.
        g_circleCarry -= circle.dy / 300.0f;
        long whole = (long)g_circleCarry;
        rows += whole;
        g_circleCarry -= whole;
    }
    else
        g_circleCarry = 0;

    LightLock_Lock(&g_logLock);
    if (m.mode == SCREEN_CONFIG_ISSUES)
    {
        // The problems at startup take every scroll control: they are what
        // the user has to read, and the log above only repeats them.  The
        // strip shows the card's position instead of the log's.
        int top = configScrollTo(m, (int)rows, t.dragging ? t.dragFraction : -1.0f);
        if (top != m.configScroll)
        {
            LightLock_Lock(&g_stateLock);
            g_shared.configScroll = top;
            LightLock_Unlock(&g_stateLock);
            m.configScroll = top;
        }
        m.logFirst = 0;
        m.logEnd = configIssueRows(m).size();
        m.logTop = top;
        m.logVisible = CONFIG_ISSUE_ROWS;
    }
    else if (m.mode == SCREEN_PATHS)
    {
        // Likewise the path picker, whose scroll controls move the highlight
        // through the list; the strip shows where the list is.
        if (t.dragging || rows != 0)
        {
            int pick = pathPickTo(m, (int)rows, t.dragging ? t.dragFraction : -1.0f);
            if (pick != m.pathPick)
            {
                LightLock_Lock(&g_stateLock);
                g_shared.pathPick = pick;
                LightLock_Unlock(&g_stateLock);
                m.pathPick = pick;
            }
        }
        m.logFirst = 0;
        m.logEnd = m.pathNames.size();
        m.logTop = pathListFirst(m);
        m.logVisible = PATH_LIST_ROWS;
    }
    else
    {
        if (t.dragging)
            g_scroll.scrollToFraction(g_log, t.dragFraction);
        else if (rows != 0)
            g_scroll.scrollBy(g_log, rows);
    }
    g_scroll.update(g_log);
    if (m.mode != SCREEN_CONFIG_ISSUES && m.mode != SCREEN_PATHS)
    {
        m.logFirst = g_log.firstRow();
        m.logEnd = g_log.endRow();
        m.logTop = g_scroll.top();
        m.logVisible = g_scroll.visibleRows();
    }
    LightLock_Unlock(&g_logLock);

    m.heldKeys = (held & ~KEY_TOUCH) | t.held;
    redraw(m, buttons);
    gspWaitForVBlank();

    pressed = ((down | t.pressed) & ~SCROLL_KEYS) | listKeys;
    return true;
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------
// What a file transfer polls on the worker thread (utils/cancel.h): START,
// without the announcement WorkerSyncUi::cancelRequested() prints.
static bool cancelPending()
{
    LightLock_Lock(&g_stateLock);
    bool cancel = g_cancel;
    LightLock_Unlock(&g_stateLock);
    return cancel;
}

bool init()
{
    gfxInit(GSP_RGB565_OES, GSP_RGB565_OES, false);
    LightLock_Init(&g_logLock);
    LightLock_Init(&g_stateLock);
    LightEvent_Init(&g_answered, RESET_ONESHOT);
    hidSetRepeatParameters(REPEAT_DELAY, REPEAT_INTERVAL);

    g_top = new Canvas(TOP_W, TOP_H);
    g_bottom = new Canvas(BOTTOM_W, BOTTOM_H);
    installStdout();
    setTransferCancelCheck(cancelPending);

    u32 ignored;
    return frame(ignored);
}

void exit()
{
    // Closed in the middle of a run: sleep and the screens as the system
    // expects them back.
    if (g_keepAwake)
    {
        setBacklights(true);
        aptSetSleepAllowed(true);
        g_keepAwake = false;
    }
    if (g_ptmuOpen)
        ptmuExit();
    g_ptmuOpen = false;
    delete g_top;
    delete g_bottom;
    g_top = g_bottom = NULL;
    gfxExit();
}

void setMenuInfo(bool configLoaded, const std::string &remotes, int pathCount,
                 const std::string &fileFilter, int configIssueCount)
{
    LightLock_Lock(&g_stateLock);
    g_shared.configIssueCount = configIssueCount;
    g_shared.starting = false;
    g_shared.configLoaded = configLoaded;
    g_shared.remotes = remotes;
    g_shared.pathCount = pathCount;
    g_shared.pathSelected = pathCount;
    g_shared.fileFilter = fileFilter;
    LightLock_Unlock(&g_stateLock);
}

// ---------------------------------------------------------------------------
// Menu
// ---------------------------------------------------------------------------
bool showConfigIssues(const std::vector<std::string> &lines, int count)
{
    LightLock_Lock(&g_stateLock);
    g_shared.configIssueLines = lines;
    g_shared.configIssueCount = count;
    g_shared.configScroll = 0;
    g_shared.mode = SCREEN_CONFIG_ISSUES;
    LightLock_Unlock(&g_stateLock);

    bool go = false;
    u32 keys;
    while (frame(keys))
    {
        if (keys & KEY_A)
        {
            go = true;
            break;
        }
        if (keys & KEY_START)
            break;
    }

    LightLock_Lock(&g_stateLock);
    g_shared.mode = SCREEN_MENU;
    LightLock_Unlock(&g_stateLock);
    return go;
}

void showStartFailure()
{
    LightLock_Lock(&g_stateLock);
    g_shared.mode = SCREEN_MENU;
    g_shared.startFailed = true;
    LightLock_Unlock(&g_stateLock);
    // Before: the app exited at once, and the reason went with the screen.
    u32 keys;
    while (frame(keys))
        if (keys & KEY_START)
            break;
}

MenuChoice waitForMenu()
{
    LightLock_Lock(&g_stateLock);
    g_shared.mode = SCREEN_MENU;
    LightLock_Unlock(&g_stateLock);

    u32 keys;
    while (frame(keys))
    {
        if (keys & KEY_A)
            return MENU_SYNC;
        if (keys & KEY_B)
            return MENU_REVIEW;
        if (keys & KEY_Y)
            return MENU_SYNC_DEBUG;
        if (keys & KEY_X)
            return MENU_PATHS;
        if (keys & KEY_START)
            return MENU_EXIT;
    }
    return MENU_EXIT;
}

void choosePaths(const std::vector<std::string> &names, const std::vector<std::string> &locals,
                 std::vector<bool> &selected)
{
    LightLock_Lock(&g_stateLock);
    g_shared.pathNames = names;
    g_shared.pathLocals = locals;
    g_shared.pathOn = selected;
    g_shared.pathOn.resize(names.size(), true);
    g_shared.pathPick = 0;
    g_shared.mode = SCREEN_PATHS;
    LightLock_Unlock(&g_stateLock);

    // Only this thread changes the model while the picker is open, so the
    // rows a key refers to are the ones the frame that read it showed.
    u32 keys;
    while (frame(keys))
    {
        LightLock_Lock(&g_stateLock);
        BottomModel &m = g_shared;
        int n = (int)m.pathOn.size(), pick = pathPickClamped(m);
        bool done = (keys & KEY_B) != 0;
        if (!done && (keys & K_LIST_ROWS))
        {
            // A tap on another row ticks it and moves the highlight there.
            for (int i = 0; i < PATH_LIST_ROWS; i++)
                if (keys & (K_LIST_ROW0 << i))
                {
                    int path = pathListFirst(m) + i;
                    if (path < n)
                    {
                        m.pathPick = path;
                        m.pathOn[path] = !m.pathOn[path];
                    }
                    break;
                }
        }
        else if (!done && (keys & KEY_A) && n > 0)
            m.pathOn[pick] = !m.pathOn[pick];
        else if (!done && (keys & KEY_Y))
        {
            // "Select all", or "Clear all" once they all are.
            bool all = true;
            for (int i = 0; i < n; i++)
                all = all && m.pathOn[i];
            for (int i = 0; i < n; i++)
                m.pathOn[i] = !all;
        }
        LightLock_Unlock(&g_stateLock);
        if (done)
            break;
    }

    LightLock_Lock(&g_stateLock);
    selected = g_shared.pathOn;
    int on = 0;
    for (bool b : selected)
        on += b ? 1 : 0;
    g_shared.pathSelected = on;
    g_shared.mode = SCREEN_MENU;
    LightLock_Unlock(&g_stateLock);
}

// ---------------------------------------------------------------------------
// Prompts
// ---------------------------------------------------------------------------
// The worker sets the mode and sleeps on g_answered; the UI thread answers by
// setting g_answer, putting the mode back to "running" and signalling.  The
// mode change is what makes a second key press in the same frame a no-op.
static int ask(ScreenMode mode)
{
    LightLock_Lock(&g_stateLock);
    if (g_closing)
    {
        LightLock_Unlock(&g_stateLock);
        return -1;
    }
    g_answer = -1;
    g_shared.mode = mode;
    LightLock_Unlock(&g_stateLock);

    LightEvent_Wait(&g_answered);

    LightLock_Lock(&g_stateLock);
    int answer = g_answer;
    LightLock_Unlock(&g_stateLock);
    return answer;
}

// A conflict's answer is the index of the side kept, or one of these.  -1 is
// what ask() returns when the app is closing, which also stops the run.
static const int ANSWER_CANCEL = -2;
static const int ANSWER_SKIP = -3;

// Call with g_stateLock held.
static void answerLocked(int answer)
{
    if (g_shared.mode != SCREEN_CONFLICT && g_shared.mode != SCREEN_SAVE_LOG &&
        g_shared.mode != SCREEN_REVIEW)
        return;
    g_answer = answer;
    g_shared.mode = SCREEN_RUNNING;
    LightEvent_Signal(&g_answered);
}

static void handleRunKeys(u32 keys)
{
    LightLock_Lock(&g_stateLock);
    switch (g_shared.mode)
    {
    case SCREEN_RUNNING:
        if ((keys & KEY_START) && !g_cancel)
        {
            g_cancel = true;
            g_shared.cancelling = true;
        }
        break;
    case SCREEN_CONFLICT:
    {
        // A list whose highlighted side A keeps; a tapped row, R (wrapping)
        // and D-pad Up/Down move the highlight.
        int sides = (int)g_shared.conflictSides.size();
        int pick = conflictPickClamped(g_shared);
        if (keys & KEY_L)
            g_shared.applyToAll = !g_shared.applyToAll;
        else if (keys & K_LIST_ROWS)
        {
            for (int i = 0; i < CONFLICT_LIST_ROWS; i++)
                if (keys & (K_LIST_ROW0 << i))
                {
                    int side = conflictListFirst(g_shared) + i;
                    if (side < sides)
                        g_shared.conflictPick = side;
                    break;
                }
        }
        else if ((keys & KEY_R) && sides > 0)
            g_shared.conflictPick = (pick + 1) % sides;
        else if (keys & KEY_DUP)
            g_shared.conflictPick = pick > 0 ? pick - 1 : 0;
        else if (keys & KEY_DDOWN)
            g_shared.conflictPick = pick + 1 < sides ? pick + 1 : pick;
        else if (keys & KEY_A)
            answerLocked(pick);
        else if (keys & KEY_X)
            answerLocked(ANSWER_SKIP);
        else if (keys & KEY_START)
        {
            g_cancel = true;
            g_shared.cancelling = true;
            answerLocked(ANSWER_CANCEL);
        }
        break;
    }
    case SCREEN_SAVE_LOG:
        if (keys & KEY_A)
            answerLocked(1);
        else if (keys & KEY_B)
            answerLocked(0);
        break;
    case SCREEN_REVIEW:
        if (keys & KEY_A)
            answerLocked(1);
        else if (keys & (KEY_B | KEY_START))
            answerLocked(0);
        break;
    default:
        break;
    }
    LightLock_Unlock(&g_stateLock);
}

// ---------------------------------------------------------------------------
// Worker
// ---------------------------------------------------------------------------
struct WorkerCall
{
    void (*fn)(void *);
    void *arg;
};

static void workerEntry(void *p)
{
    WorkerCall *call = (WorkerCall *)p;
    call->fn(call->arg);
    g_workerDone = true;
}

void runWorker(void (*fn)(void *), void *arg)
{
    LightLock_Lock(&g_stateLock);
    g_shared.mode = SCREEN_RUNNING;
    g_shared.debugRun = debugEnabled();
    g_shared.provider.clear();
    g_shared.entry.clear();
    g_shared.cancelling = false;
    g_shared.applyToAll = false;
    g_cancel = false;
    g_closing = false;
    g_workerDone = false;
    g_runStarted = osGetTime();
    LightLock_Unlock(&g_stateLock);

    // The previous run stays in the scrollback; a new one starts at the end.
    LightLock_Lock(&g_logLock);
    g_scroll.scrollToEnd(g_log);
    LightLock_Unlock(&g_logLock);

    // Below the UI thread, so a frame is never late because a transfer is
    // hashing a file; on the app core, where the network calls block anyway.
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    WorkerCall call = {fn, arg};
    Thread worker = threadCreate(workerEntry, &call, 256 * 1024,
                                 prio < 0x3F ? prio + 1 : 0x3F, -2, false);
    if (worker == NULL)
    {
        // The old fallback ran the sync on this thread, and its first
        // question waited for an answer only this thread could give: hung
        // (#62 N8).  Once more on the system core (APT_SetAppCpuTimeLimit()
        // gives the app 30% of it), then give up and say so.
        debugf("threadCreate failed on the app core, trying the system core\n");
        worker = threadCreate(workerEntry, &call, 256 * 1024,
                              prio < 0x3F ? prio + 1 : 0x3F, 1, false);
    }
    if (worker == NULL)
    {
        printf(CONSOLE_RED "Cannot start the sync: not enough memory\n"
               "for its thread. Restart 3DSync." CONSOLE_RESET "\n");
        setLastResult("could not start", false);
        LightLock_Lock(&g_stateLock);
        g_workerDone = true;
        LightLock_Unlock(&g_stateLock);
    }

    u32 keys;
    while (!g_workerDone)
    {
        if (!frame(keys))
        {
            // Closing: stop at the next file, answer any open question with
            // "stop", and wait for the worker — its manifest save included.
            LightLock_Lock(&g_stateLock);
            g_closing = true;
            g_cancel = true;
            answerLocked(-1);
            LightLock_Unlock(&g_stateLock);
            break;
        }
        handleRunKeys(keys);
    }

    if (worker != NULL)
    {
        threadJoin(worker, U64_MAX);
        threadFree(worker);
    }

    LightLock_Lock(&g_stateLock);
    g_shared.mode = SCREEN_MENU;
    g_shared.debugRun = false;
    LightLock_Unlock(&g_stateLock);
}

void setActivity(const std::string &provider, const std::string &entry)
{
    LightLock_Lock(&g_stateLock);
    g_shared.provider = provider;
    g_shared.entry = entry;
    LightLock_Unlock(&g_stateLock);
}

void setLastResult(const std::string &text, bool ok)
{
    LightLock_Lock(&g_stateLock);
    g_shared.lastResult = text;
    g_shared.lastResultOk = ok;
    LightLock_Unlock(&g_stateLock);
}

bool askSaveLog(unsigned kilobytes)
{
    LightLock_Lock(&g_stateLock);
    g_shared.logKilobytes = kilobytes;
    LightLock_Unlock(&g_stateLock);
    return ask(SCREEN_SAVE_LOG) == 1;
}

bool askStartTransfers(int downloads, int uploads)
{
    LightLock_Lock(&g_stateLock);
    g_shared.reviewDownloads = downloads;
    g_shared.reviewUploads = uploads;
    LightLock_Unlock(&g_stateLock);
    return ask(SCREEN_REVIEW) == 1;
}

// Only the UI thread touches the screens and sleep, so the lid is watched
// from frame(); this only flips the switches the worker owns.
void setUnattended(bool on)
{
    // Sleep follows in frame(), which owns it.
    LightLock_Lock(&g_stateLock);
    g_unattended = on;
    g_shared.unattended = on;
    LightLock_Unlock(&g_stateLock);
}

// gsp::Lcd is opened for the one call and closed again.  The system needs
// that service itself, to dim the screens after a while without input among
// other things: an app that kept a session open from start to exit froze the
// whole console at the menu, HOME included.
static void setBacklights(bool on)
{
    Result res = gspLcdInit();
    if (R_FAILED(res))
    {
        debugf("gspLcdInit failed (0x%08lx), backlights left as they are\n", (unsigned long)res);
        return;
    }
    if (on)
        GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH);
    else
        GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTH);
    gspLcdExit();
}

// Called from frame(): dark screens while the lid is closed during an
// unattended run, lit again when it opens or the run ends.  ptm:u, which
// reads the lid, is held only for that run, for the same reason as gsp::Lcd.
static void watchLid(bool unattended)
{
    if (unattended && !g_ptmuOpen)
    {
        Result res = ptmuInit();
        g_ptmuOpen = R_SUCCEEDED(res);
        if (!g_ptmuOpen)
            debugf("ptmuInit failed (0x%08lx), the lid is not watched\n", (unsigned long)res);
    }
    else if (!unattended && g_ptmuOpen)
    {
        ptmuExit();
        g_ptmuOpen = false;
    }
    bool closed = false;
    if (g_ptmuOpen)
    {
        u8 open = 1;
        if (R_SUCCEEDED(PTMU_GetShellState(&open)))
            closed = (open == 0);
    }
    if (closed == g_lidClosed)
        return;
    g_lidClosed = closed;
    setBacklights(!closed);
}

// ---------------------------------------------------------------------------
// WorkerSyncUi
// ---------------------------------------------------------------------------
WorkerSyncUi::WorkerSyncUi() : _cancelled(false), _announced(false), _applyAllSkip(false) {}

bool WorkerSyncUi::cancelRequested()
{
    if (!_cancelled)
    {
        LightLock_Lock(&g_stateLock);
        _cancelled = g_cancel;
        LightLock_Unlock(&g_stateLock);
        if (_cancelled && !_announced)
        {
            printf("  -> Cancellation requested\n");
            _announced = true;
        }
    }
    return _cancelled;
}

void WorkerSyncUi::requestCancel()
{
    _cancelled = true;
    LightLock_Lock(&g_stateLock);
    g_cancel = true;
    g_shared.cancelling = true;
    LightLock_Unlock(&g_stateLock);
}

ConflictChoice WorkerSyncUi::resolveConflict(const std::string &localPath,
                                             const std::vector<std::string> &sides)
{
    // "For all" remembers a side by name, so it answers every later conflict
    // that side is part of; one it is not part of is asked again.
    if (_applyAllSkip)
        return ConflictChoice::skip();
    for (size_t i = 0; i < sides.size() && !_applyAllSide.empty(); i++)
        if (sides[i] == _applyAllSide)
            return ConflictChoice::keep((int)i);

    LightLock_Lock(&g_stateLock);
    g_shared.conflictPath = localPath;
    g_shared.conflictSides = sides;
    g_shared.conflictPick = 0;
    g_shared.applyToAll = false;
    LightLock_Unlock(&g_stateLock);

    int answer = ask(SCREEN_CONFLICT);
    if (answer != ANSWER_SKIP && (answer < 0 || answer >= (int)sides.size()))
    {
        // The engine says "Sync cancelled" itself; announcing the request
        // as well would print the same thing twice.
        _cancelled = _announced = true;
        return ConflictChoice::cancel();
    }

    LightLock_Lock(&g_stateLock);
    bool forAll = g_shared.applyToAll;
    LightLock_Unlock(&g_stateLock);
    if (answer == ANSWER_SKIP)
    {
        _applyAllSkip = forAll;
        return ConflictChoice::skip();
    }
    if (forAll)
        _applyAllSide = sides[answer];
    return ConflictChoice::keep(answer);
}

} // namespace frontend
