#include "screens.h"

#include <stdio.h>

#include "../version.h"

namespace ui
{

// ---------------------------------------------------------------------------
// Palette
// ---------------------------------------------------------------------------
static const Color C_BG = rgb(0x10, 0x13, 0x1A);
static const Color C_BG2 = rgb(0x18, 0x1C, 0x26);
static const Color C_PANEL = rgb(0x1E, 0x23, 0x2E);
static const Color C_RAISED = rgb(0x2A, 0x31, 0x3F);
static const Color C_PRESSED = rgb(0x3A, 0x45, 0x5A);
static const Color C_LINE = rgb(0x2C, 0x33, 0x40);
static const Color C_TEXT = rgb(0xEC, 0xEF, 0xF4);
static const Color C_DIM = rgb(0x95, 0x9E, 0xB0);
static const Color C_FAINT = rgb(0x55, 0x5E, 0x70);
static const Color C_ACCENT = rgb(0x4F, 0x8E, 0xF7);
static const Color C_ACCENT_DOWN = rgb(0x6C, 0xA2, 0xFF);
static const Color C_DANGER = rgb(0xC9, 0x4A, 0x4A);
static const Color C_DANGER_DOWN = rgb(0xE0, 0x62, 0x62);
static const Color C_GOOD = rgb(0x5F, 0xD3, 0x93);
static const Color C_BAD = rgb(0xFF, 0x70, 0x70);
static const Color C_WARN = rgb(0xFF, 0xC1, 0x5C);
static const Color C_DEBUG = rgb(0xC7, 0x7D, 0xFF);

// Log colours for LogColor, readable on C_BG.
static const Color kLogColors[] = {
    rgb(0xD5, 0xDA, 0xE3), // default
    rgb(0x6B, 0x74, 0x86), // black
    rgb(0xFF, 0x70, 0x70), // red
    rgb(0x6E, 0xDB, 0x9C), // green
    rgb(0xFF, 0xC8, 0x6A), // yellow
    rgb(0x6F, 0xA3, 0xFF), // blue
    rgb(0xC7, 0x8C, 0xFF), // magenta — debugf() lines
    rgb(0x5E, 0xD6, 0xE6), // cyan
    rgb(0xFF, 0xFF, 0xFF), // white
};

BottomModel::BottomModel()
    : mode(SCREEN_MENU), debugRun(false), starting(true), startFailed(false), configLoaded(false), pathCount(0),
      pathSelected(0), lastResultOk(true), configIssueCount(0), elapsedSeconds(0), spinnerFrame(0), cancelling(false),
      unattended(false), conflictPick(0), applyToAll(false), logKilobytes(0),
      reviewDownloads(0), reviewUploads(0), configScroll(0), pathPick(0), heldKeys(0), logFirst(0),
      logEnd(0), logTop(0), logVisible(LOG_ROWS)
{
}

static const char *keyName(uint32_t key)
{
    switch (key)
    {
    case K_A: return "A";
    case K_B: return "B";
    case K_X: return "X";
    case K_Y: return "Y";
    case K_L: return "L";
    case K_R: return "R";
    case K_START: return "START";
    case K_SELECT: return "SELECT";
    default: return "";
    }
}

// The face buttons are round and lettered on the console; the shoulder and
// START buttons are drawn as a pill so the badge reads as the same shape.
static bool isFaceKey(uint32_t key)
{
    return key == K_A || key == K_B || key == K_X || key == K_Y;
}

static int badgeWidth(uint32_t key)
{
    if (!keyName(key)[0])
        return 0;
    return isFaceKey(key) ? 18 : textWidth(kFontSmall, keyName(key)) + 12;
}

// Badge, gap and label: what a button needs before any padding.
static int contentWidth(const Button &b)
{
    return badgeWidth(b.key) + 7 + textWidth(kFontBold, b.label);
}

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------
// Left column: the card (36..154) and two rows of buttons.  Right column:
// the scroll strip.
static const int COL_X = 6, COL_W = 270;
static const int ROW1_Y = 160, ROW2_Y = 200, BTN_H = 34, GAP = 6;

// The card every screen but the conflict draws in the left column.
static const int CARD_X = COL_X, CARD_Y = 36, CARD_W = COL_W;
static const int CARD_IN = CARD_X + 12, CARD_TEXT_W = CARD_W - 24;

// The menu card's PATHS line is a button: tapping it, or X, opens the picker.
static const Rect PATHS_FIELD = {CARD_X + 6, CARD_Y + 47, CARD_W - 12, 30};

static Button makeButton(int x, int y, int w, uint32_t key, const std::string &label,
                         ButtonStyle style = BUTTON_NORMAL, bool enabled = true)
{
    Button b;
    b.rect.x = x;
    b.rect.y = y;
    b.rect.w = w;
    b.rect.h = BTN_H;
    b.key = key;
    b.label = label;
    b.style = style;
    b.enabled = enabled;
    b.repeats = false;
    return b;
}

// n equal buttons across the column at height y, starting at slot `from`.
static int slotX(int i, int n) { return COL_X + i * (COL_W + GAP) / n; }
static int slotW(int n) { return (COL_W - (n - 1) * GAP) / n; }

// The conflict list: under a short card, down to the last row of buttons.
static const int LIST_Y = 74, LIST_ROW_H = 30;

bool conflictUsesList(const BottomModel &m)
{
    return m.mode == SCREEN_CONFLICT;
}

int conflictPickClamped(const BottomModel &m)
{
    int n = (int)m.conflictSides.size();
    return m.conflictPick >= 0 && m.conflictPick < n ? m.conflictPick : 0;
}

// The first of n items on screen when `rows` fit and `pick` must be one.
static int listFirst(int n, int pick, int rows)
{
    if (n <= rows)
        return 0;
    int first = pick - (rows - 1);
    if (first < 0)
        first = 0;
    if (first > n - rows)
        first = n - rows;
    return first;
}

int conflictListFirst(const BottomModel &m)
{
    return listFirst((int)m.conflictSides.size(), conflictPickClamped(m), CONFLICT_LIST_ROWS);
}

// The path picker: a line saying how many are ticked, then the list down to
// the last row of buttons.
static const int PATH_LIST_Y = 58, PATH_ROW_H = 34;

int pathPickClamped(const BottomModel &m)
{
    int n = (int)m.pathNames.size();
    return m.pathPick >= 0 && m.pathPick < n ? m.pathPick : 0;
}

int pathListFirst(const BottomModel &m)
{
    return listFirst((int)m.pathNames.size(), pathPickClamped(m), PATH_LIST_ROWS);
}

int pathPickTo(const BottomModel &m, int rows, float fraction)
{
    int last = (int)m.pathNames.size() - 1;
    if (last < 0)
        return 0;
    int pick = fraction >= 0 ? (int)(last * (fraction > 1 ? 1 : fraction) + 0.5f)
                             : pathPickClamped(m) + rows;
    return pick < 0 ? 0 : (pick > last ? last : pick);
}

static bool allPathsOn(const BottomModel &m)
{
    for (bool on : m.pathOn)
        if (!on)
            return false;
    return true;
}

// "4 sync paths" while every one is ticked, "3 of 4 sync paths" otherwise.
static std::string pathsLabel(const BottomModel &m)
{
    char buf[48];
    if (m.pathSelected >= m.pathCount)
        snprintf(buf, sizeof(buf), "%d sync path%s", m.pathCount, m.pathCount == 1 ? "" : "s");
    else
        snprintf(buf, sizeof(buf), "%d of %d sync paths", m.pathSelected, m.pathCount);
    return buf;
}

// "Keep Dropbox", or just "Dropbox" where that would not fit with a little
// padding either side.
static std::string keepLabel(uint32_t key, const std::string &side, int width)
{
    Button b = makeButton(0, 0, width, key, "Keep " + side);
    if (contentWidth(b) + 14 > width)
        b.label = side;
    return b.label;
}

std::vector<Button> bottomButtons(const BottomModel &m)
{
    std::vector<Button> b;
    switch (m.mode)
    {
    case SCREEN_MENU:
        b.push_back(makeButton(slotX(0, 2), ROW1_Y, slotW(2), K_A, "Sync now", BUTTON_PRIMARY,
                               !m.starting));
        b.push_back(makeButton(slotX(1, 2), ROW1_Y, slotW(2), K_B, "Review first", BUTTON_NORMAL,
                               !m.starting));
        b.push_back(makeButton(slotX(0, 2), ROW2_Y, slotW(2), K_Y, "Debug sync", BUTTON_NORMAL,
                               !m.starting));
        b.push_back(makeButton(slotX(1, 2), ROW2_Y, slotW(2), K_START, "Exit", BUTTON_NORMAL,
                               !m.starting || m.startFailed));
        if (!m.starting && m.configLoaded && m.pathCount > 0)
        {
            Button field = makeButton(0, 0, 0, K_X, pathsLabel(m), BUTTON_FIELD);
            field.rect = PATHS_FIELD;
            b.push_back(field);
        }
        break;
    case SCREEN_PATHS:
    {
        // Every row is a tick box.  The highlighted one is the A button; the
        // others report a row bit, and tapping one ticks it as well, so the
        // stylus never needs two taps where the buttons need D-pad and A.
        int pick = pathPickClamped(m), first = pathListFirst(m);
        int shown = (int)m.pathNames.size() - first;
        if (shown > PATH_LIST_ROWS)
            shown = PATH_LIST_ROWS;
        for (int i = 0; i < shown; i++)
        {
            int path = first + i;
            Button row = makeButton(COL_X, PATH_LIST_Y + i * PATH_ROW_H, COL_W,
                                    path == pick ? K_A : K_LIST_ROW0 << i, m.pathNames[path],
                                    BUTTON_CHECK);
            row.rect.h = PATH_ROW_H;
            b.push_back(row);
        }
        b.push_back(makeButton(slotX(0, 2), ROW2_Y, slotW(2), K_B, "Done", BUTTON_PRIMARY));
        b.push_back(makeButton(slotX(1, 2), ROW2_Y, slotW(2), K_Y,
                               allPathsOn(m) ? "Clear all" : "Select all"));
        break;
    }
    case SCREEN_RUNNING:
        b.push_back(makeButton(COL_X, ROW2_Y, COL_W, K_START,
                               m.cancelling ? "Cancelling\xE2\x80\xA6" : "Cancel sync",
                               BUTTON_DANGER, !m.cancelling));
        break;
    case SCREEN_CONFLICT:
        {
            // The sides as a list in the space of the card and the first row:
            // the highlighted side is the A button, the others only highlight
            // themselves when tapped.
            int pick = conflictPickClamped(m), first = conflictListFirst(m);
            int shown = (int)m.conflictSides.size() - first;
            if (shown > CONFLICT_LIST_ROWS)
                shown = CONFLICT_LIST_ROWS;
            for (int i = 0; i < shown; i++)
            {
                int side = first + i, y = LIST_Y + i * LIST_ROW_H;
                const std::string &name = m.conflictSides[side];
                Button row = side == pick ? makeButton(COL_X, y, COL_W, K_A,
                                                       keepLabel(K_A, name, COL_W),
                                                       BUTTON_PRIMARY)
                                          : makeButton(COL_X, y, COL_W, K_LIST_ROW0 << i, name,
                                                       BUTTON_ROW);
                row.rect.h = LIST_ROW_H; // stacked like a list, not spaced like buttons
                b.push_back(row);
            }
        }
        {
            // Three to a row is too tight for equal thirds once START's badge
            // is in one of them, so each gets its content plus a share of
            // what is left over.
            Button row[3] = {makeButton(0, ROW2_Y, 0, K_X, "Skip"),
                             makeButton(0, ROW2_Y, 0, K_L, "For all", BUTTON_TOGGLE),
                             makeButton(0, ROW2_Y, 0, K_START, "Stop", BUTTON_DANGER)};
            int natural[3], used = 2 * GAP;
            for (int i = 0; i < 3; i++)
            {
                natural[i] = contentWidth(row[i]) + 16;
                used += natural[i];
            }
            int x = COL_X, spare = COL_W - used;
            for (int i = 0; i < 3; i++)
            {
                row[i].rect.x = x;
                row[i].rect.w = i == 2 ? COL_X + COL_W - x : natural[i] + spare / 3;
                x += row[i].rect.w + GAP;
                b.push_back(row[i]);
            }
        }
        break;
    case SCREEN_REVIEW:
        b.push_back(makeButton(slotX(0, 2), ROW2_Y, slotW(2), K_A, "Start", BUTTON_PRIMARY));
        b.push_back(makeButton(slotX(1, 2), ROW2_Y, slotW(2), K_B, "Cancel"));
        break;
    case SCREEN_SAVE_LOG:
        b.push_back(makeButton(slotX(0, 2), ROW2_Y, slotW(2), K_A, "Save log", BUTTON_PRIMARY));
        b.push_back(makeButton(slotX(1, 2), ROW2_Y, slotW(2), K_B, "Discard"));
        break;
    case SCREEN_CONFIG_ISSUES:
        b.push_back(makeButton(slotX(0, 2), ROW2_Y, slotW(2), K_A, "Continue", BUTTON_PRIMARY));
        b.push_back(makeButton(slotX(1, 2), ROW2_Y, slotW(2), K_START, "Exit"));
        break;
    }

    Button up = makeButton(0, 0, 0, K_DUP, "");
    up.rect = STRIP_UP;
    up.repeats = true;
    b.push_back(up);
    Button down = makeButton(0, 0, 0, K_DDOWN, "");
    down.rect = STRIP_DOWN;
    down.repeats = true;
    b.push_back(down);
    return b;
}

int hitButton(const std::vector<Button> &buttons, int x, int y)
{
    for (size_t i = 0; i < buttons.size(); i++)
        if (buttons[i].enabled && buttons[i].rect.contains(x, y))
            return (int)i;
    return -1;
}

// ---------------------------------------------------------------------------
// Pieces
// ---------------------------------------------------------------------------
static int drawKeyBadge(Canvas &c, int x, int cy, uint32_t key, Color bg, Color fg)
{
    const char *name = keyName(key);
    if (isFaceKey(key))
    {
        c.circle(x + 9, cy, 9, bg);
        c.textCentered(kFontBold, x + 9, cy - 9, name, fg);
        return 18;
    }
    int w = textWidth(kFontSmall, name) + 12;
    c.roundRect(x, cy - 8, w, 16, 8, bg);
    c.textCentered(kFontSmall, x + w / 2, cy - 7, name, fg);
    return w;
}

// A row of the conflict list: flat on the list's panel, a line above it.
static void drawListRow(Canvas &c, const Button &b, const BottomModel &m)
{
    const Rect &r = b.rect;
    if (m.heldKeys & b.key)
        c.roundRect(r.x, r.y, r.w, r.h, 9, C_PRESSED);
    else if (r.y > LIST_Y)
        c.fill(r.x + 12, r.y, r.w - 24, 1, C_LINE);
    c.textMiddle(kFontBold, r.x + 14, r.y, r.h, b.label, C_TEXT, r.w - 28);
}

static void drawTick(Canvas &c, int cx, int cy, Color col)
{
    c.fill(cx - 3, cy, 2, 2, col);
    c.fill(cx - 1, cy + 1, 2, 2, col);
    c.fill(cx + 1, cy - 3, 2, 5, col);
}

// A check mark for a 16-pixel box: a short stroke down, a long one up.
static void drawCheckMark(Canvas &c, int cx, int cy, Color col)
{
    for (int i = 0; i <= 3; i++)
        c.fill(cx - 5 + i, cy - 1 + i, 2, 2, col);
    for (int i = 0; i <= 6; i++)
        c.fill(cx - 2 + i, cy + 2 - i, 2, 2, col);
}

// The menu card's PATHS line: a raised strip with X's badge at its end.
static void drawPathsField(Canvas &c, const Button &b, const BottomModel &m)
{
    const Rect &r = b.rect;
    c.roundRect(r.x, r.y, r.w, r.h, 8, (m.heldKeys & b.key) ? C_PRESSED : C_RAISED);
    c.text(kFontSmall, CARD_IN, r.y + 8, "PATHS", C_FAINT);
    c.textMiddle(kFontBody, CARD_IN + 62, r.y, r.h, b.label,
                 m.pathSelected > 0 ? C_TEXT : C_WARN, r.x + r.w - 34 - (CARD_IN + 62));
    drawKeyBadge(c, r.x + r.w - 26, r.y + r.h / 2, K_X, C_BG, C_TEXT);
}

// A row of the path picker: tick box, name, and the folder on the SD card.
static void drawCheckRow(Canvas &c, const Button &b, const BottomModel &m)
{
    const Rect &r = b.rect;
    int path = pathListFirst(m) + (r.y - PATH_LIST_Y) / PATH_ROW_H;
    bool on = path < (int)m.pathOn.size() && m.pathOn[path];
    bool lit = b.key == K_A, down = (m.heldKeys & b.key) != 0;
    if (lit || down)
        c.roundRect(r.x, r.y, r.w, r.h, 9, down ? C_PRESSED : C_RAISED);
    else if (r.y > PATH_LIST_Y)
        c.fill(r.x + 12, r.y, r.w - 24, 1, C_LINE);
    if (lit)
        c.roundRectOutline(r.x, r.y, r.w, r.h, 9, C_ACCENT);

    int bx = r.x + 12, cy = r.y + r.h / 2;
    if (on)
    {
        c.roundRect(bx, cy - 8, 16, 16, 4, C_ACCENT);
        drawCheckMark(c, bx + 8, cy, C_TEXT);
    }
    else
        c.roundRectOutline(bx, cy - 8, 16, 16, 4, C_DIM);

    // Room for A's badge on the highlighted row, and the scroll marks.
    int tx = bx + 26, tw = r.x + r.w - 46 - tx;
    c.text(kFontBold, tx, r.y + 1, b.label, on ? C_TEXT : C_DIM, tw);
    if (path < (int)m.pathLocals.size())
        c.text(kFontSmall, tx, r.y + 18, m.pathLocals[path], on ? C_DIM : C_FAINT, tw);
    if (lit)
        drawKeyBadge(c, r.x + r.w - 40, cy, K_A, rgb(0x24, 0x4F, 0x9E), C_TEXT);
}

static void drawButton(Canvas &c, const Button &b, const BottomModel &m)
{
    if (b.style == BUTTON_ROW)
    {
        drawListRow(c, b, m);
        return;
    }
    if (b.style == BUTTON_FIELD)
    {
        drawPathsField(c, b, m);
        return;
    }
    if (b.style == BUTTON_CHECK)
    {
        drawCheckRow(c, b, m);
        return;
    }
    bool down = b.enabled && (m.heldKeys & b.key);
    bool lit = b.style == BUTTON_TOGGLE && m.applyToAll;
    Color bg, fg = C_TEXT, badgeBg = C_BG, badgeFg = C_TEXT;
    switch (b.style)
    {
    case BUTTON_PRIMARY:
        bg = down ? C_ACCENT_DOWN : C_ACCENT;
        badgeBg = rgb(0x24, 0x4F, 0x9E);
        break;
    case BUTTON_DANGER:
        bg = down ? C_DANGER_DOWN : C_DANGER;
        badgeBg = rgb(0x7A, 0x22, 0x22);
        break;
    default:
        bg = down ? C_PRESSED : (lit ? rgb(0x2B, 0x4A, 0x7C) : C_RAISED);
        break;
    }
    if (!b.enabled)
    {
        bg = C_PANEL;
        fg = C_FAINT;
        badgeBg = C_BG2;
        badgeFg = C_FAINT;
    }

    const Rect &r = b.rect;
    c.roundRect(r.x, r.y, r.w, r.h, 9, bg);
    if (lit)
        c.roundRectOutline(r.x, r.y, r.w, r.h, 9, C_ACCENT);

    int badgeW = badgeWidth(b.key);
    int contentW = contentWidth(b);
    int x = r.x + (r.w - contentW) / 2;
    if (x < r.x + 7)
        x = r.x + 7;
    drawKeyBadge(c, x, r.y + r.h / 2, b.key, badgeBg, badgeFg);
    c.textMiddle(kFontBold, x + badgeW + 7, r.y, r.h, b.label, fg,
                 r.x + r.w - (x + badgeW + 7) - 4);

    if (b.style == BUTTON_TOGGLE)
    {
        // The state as a tick on the corner, so the label can keep saying
        // what the key does and the button need not be any wider.
        int cx = r.x + r.w - 4, cy = r.y + 4;
        c.circle(cx, cy, 7, lit ? C_ACCENT : C_PANEL);
        c.roundRectOutline(cx - 7, cy - 7, 14, 14, 7, lit ? C_TEXT : C_FAINT);
        if (lit)
            drawTick(c, cx, cy, C_TEXT);
    }
}

static void drawArrowButton(Canvas &c, const Button &b, const BottomModel &m, int dir)
{
    bool down = (m.heldKeys & b.key) != 0;
    const Rect &r = b.rect;
    c.roundRect(r.x, r.y, r.w, r.h, 9, down ? C_PRESSED : C_RAISED);
    c.triangle(r.x + r.w / 2, r.y + r.h / 2, 7, dir, down ? C_TEXT : C_DIM);
}

static void drawScrollTrack(Canvas &c, const BottomModel &m)
{
    const Rect &t = STRIP_TRACK;
    c.roundRect(t.x, t.y, t.w, t.h, 9, C_PANEL);
    int rail = t.x + t.w / 2 - 1;
    c.fill(rail, t.y + 8, 2, t.h - 16, C_LINE);

    size_t total = m.logEnd > m.logFirst ? m.logEnd - m.logFirst : 0;
    int inner = t.h - 8;
    int thumb = inner, pos = 0;
    if (total > (size_t)m.logVisible)
    {
        thumb = (int)(inner * (size_t)m.logVisible / total);
        if (thumb < 16)
            thumb = 16;
        size_t range = total - m.logVisible;
        pos = (int)((inner - thumb) * (m.logTop - m.logFirst) / range);
    }
    c.roundRect(t.x + 9, t.y + 4 + pos, t.w - 18, thumb, 6, total ? C_FAINT : C_LINE);
}

static void drawStatusPill(Canvas &c, int rx, const char *text, Color dot)
{
    int w = textWidth(kFontSmall, text) + 24;
    c.roundRect(rx - w, 8, w, 18, 9, C_PANEL);
    c.circle(rx - w + 10, 17, 3, dot);
    c.text(kFontSmall, rx - w + 17, 10, text, C_DIM);
}

static void drawHeader(Canvas &c, const BottomModel &m)
{
    c.vgradient(0, 0, BOTTOM_W, 32, C_BG2, C_BG);
    int x = c.text(kFontTitle, 10, 5, "3DSync", C_TEXT);
    c.text(kFontSmall, x + 6, 14, "v" APP_VERSION, C_FAINT);

    switch (m.mode)
    {
    case SCREEN_MENU:
        if (m.startFailed)
            drawStatusPill(c, BOTTOM_W - 6, "Failed", C_DANGER);
        else if (!m.starting && m.configIssueCount > 0)
            drawStatusPill(c, BOTTOM_W - 6, "Check config", C_WARN);
        else
            drawStatusPill(c, BOTTOM_W - 6, m.starting ? "Starting" : "Ready",
                           m.starting ? C_FAINT : C_GOOD);
        break;
    case SCREEN_CONFIG_ISSUES:
        drawStatusPill(c, BOTTOM_W - 6, "Check config", C_WARN);
        break;
    case SCREEN_RUNNING:
        drawStatusPill(c, BOTTOM_W - 6, m.debugRun ? "Syncing \xC2\xB7 debug" : "Syncing",
                       m.debugRun ? C_DEBUG : C_ACCENT);
        break;
    case SCREEN_CONFLICT:
        drawStatusPill(c, BOTTOM_W - 6, "Your call", C_WARN);
        break;
    case SCREEN_SAVE_LOG:
        drawStatusPill(c, BOTTOM_W - 6, m.debugRun ? "Debug log" : "Log",
                       m.debugRun ? C_DEBUG : C_ACCENT);
        break;
    case SCREEN_REVIEW:
        drawStatusPill(c, BOTTOM_W - 6, "Review", C_ACCENT);
        break;
    case SCREEN_PATHS:
        drawStatusPill(c, BOTTOM_W - 6, "Choose paths", C_ACCENT);
        break;
    }
}

static void drawSpinner(Canvas &c, int cx, int cy, unsigned frame)
{
    // Eight dots, the brightest one stepping round; a tail fades behind it.
    static const int dx[8] = {0, 6, 8, 6, 0, -6, -8, -6};
    static const int dy[8] = {-8, -6, 0, 6, 8, 6, 0, -6};
    for (int i = 0; i < 8; i++)
    {
        int age = (int)((frame - i) & 7);
        Color col = age == 0 ? C_ACCENT_DOWN : (age < 3 ? C_ACCENT : C_LINE);
        c.circle(cx + dx[i], cy + dy[i], 2, col);
    }
}

static void drawLines(Canvas &c, const Font &f, int x, int y, int lineH,
                      const std::vector<std::string> &lines, Color col)
{
    for (size_t i = 0; i < lines.size(); i++)
        c.text(f, x, y + (int)i * lineH, lines[i], col);
}

// ---------------------------------------------------------------------------
// Cards
// ---------------------------------------------------------------------------
static void drawMenuCard(Canvas &c, const BottomModel &m)
{
    c.roundRect(CARD_X, CARD_Y, CARD_W, ROW1_Y - GAP - CARD_Y, 12, C_PANEL);
    if (m.startFailed)
    {
        c.text(kFontTitle, CARD_IN, CARD_Y + 8, "Cannot start", C_WARN);
        drawLines(c, kFontBody, CARD_IN, CARD_Y + 38, 17,
                  wrapText(kFontBody, "A system service did not start; the log above says "
                           "which. Restart the console and try again.", CARD_TEXT_W, 4), C_DIM);
        return;
    }
    if (m.starting)
    {
        c.text(kFontTitle, CARD_IN, CARD_Y + 8, "Starting\xE2\x80\xA6", C_DIM);
        return;
    }
    if (!m.configLoaded)
    {
        c.text(kFontTitle, CARD_IN, CARD_Y + 8, "No configuration", C_WARN);
        drawLines(c, kFontBody, CARD_IN, CARD_Y + 38, 17,
                  wrapText(kFontBody, "3DSync.ini could not be read from /3ds/3DSync/. "
                           "Create it with the configurator:", CARD_TEXT_W, 3), C_DIM);
        c.text(kFontBody, CARD_IN, CARD_Y + 89, "3dsync.vllni.dev", C_ACCENT);
        return;
    }

    c.text(kFontTitle, CARD_IN, CARD_Y + 4, "Ready to sync", C_TEXT);
    c.text(kFontSmall, CARD_IN, CARD_Y + 31, "REMOTES", C_FAINT);
    c.text(kFontBody, CARD_IN + 62, CARD_Y + 29,
           m.remotes.empty() ? std::string("none configured") : m.remotes,
           m.remotes.empty() ? C_WARN : C_TEXT, CARD_TEXT_W - 62);
    // With paths to choose from, the PATHS line is a button (drawPathsField).
    if (m.pathCount == 0)
    {
        c.text(kFontSmall, CARD_IN, PATHS_FIELD.y + 8, "PATHS", C_FAINT);
        c.textMiddle(kFontBody, CARD_IN + 62, PATHS_FIELD.y, PATHS_FIELD.h, "none configured",
                     C_WARN);
    }
    // Dim while it is the default, so a filter that is on stands out.
    bool allFiles = m.fileFilter.empty() || m.fileFilter == "all files";
    c.text(kFontSmall, CARD_IN, CARD_Y + 83, "FILES", C_FAINT);
    c.text(kFontBody, CARD_IN + 62, CARD_Y + 81, allFiles ? std::string("all files") : m.fileFilter,
           allFiles ? C_DIM : C_TEXT, CARD_TEXT_W - 62);
    c.text(kFontSmall, CARD_IN, CARD_Y + 102, "LAST RUN", C_FAINT);
    if (m.lastResult.empty())
        c.text(kFontBody, CARD_IN + 62, CARD_Y + 100, "not yet", C_DIM);
    else
    {
        c.circle(CARD_IN + 66, CARD_Y + 108, 3, m.lastResultOk ? C_GOOD : C_BAD);
        c.text(kFontBody, CARD_IN + 74, CARD_Y + 100, m.lastResult, C_TEXT, CARD_TEXT_W - 74);
    }
}

// Above the picker's list: what it is for, and how many are ticked.
static void drawPathsCard(Canvas &c, const BottomModel &m)
{
    int on = 0;
    for (bool b : m.pathOn)
        on += b ? 1 : 0;
    char count[32];
    snprintf(count, sizeof(count), "%d of %d", on, (int)m.pathOn.size());
    c.text(kFontBold, CARD_IN, CARD_Y + 1, "Sync these paths", C_TEXT);
    c.textRight(kFontSmall, CARD_X + CARD_W - 12, CARD_Y + 4, count, on ? C_DIM : C_WARN);

    int n = (int)m.pathNames.size();
    int rows = n < PATH_LIST_ROWS ? n : PATH_LIST_ROWS;
    if (rows > 0)
        c.roundRect(COL_X, PATH_LIST_Y, COL_W, rows * PATH_ROW_H, 10, C_PANEL);
}

// Paths scrolled out of the list: a small arrow at that end.
static void drawPathListMarks(Canvas &c, const BottomModel &m)
{
    int first = pathListFirst(m), n = (int)m.pathNames.size();
    int cx = COL_X + COL_W - 12;
    if (first > 0)
        c.triangle(cx, PATH_LIST_Y + 6, 5, -1, C_DIM);
    if (first + PATH_LIST_ROWS < n)
        c.triangle(cx, PATH_LIST_Y + PATH_LIST_ROWS * PATH_ROW_H - 6, 5, 1, C_DIM);
}

static void drawRunningCard(Canvas &c, const BottomModel &m)
{
    c.roundRect(CARD_X, CARD_Y, CARD_W, ROW2_Y - GAP - CARD_Y, 12, C_PANEL);
    if (m.cancelling)
        c.circle(CARD_IN + 10, CARD_Y + 20, 6, C_WARN);
    else
        drawSpinner(c, CARD_IN + 10, CARD_Y + 20, m.spinnerFrame);
    c.text(kFontTitle, CARD_IN + 30, CARD_Y + 8,
           m.cancelling ? "Stopping" : (m.unattended ? "Transferring" : "Syncing"), C_TEXT);

    char clock[16];
    snprintf(clock, sizeof(clock), "%u:%02u", m.elapsedSeconds / 60, m.elapsedSeconds % 60);
    c.textRight(kFontBody, CARD_X + CARD_W - 12, CARD_Y + 12, clock, C_DIM);

    int y = CARD_Y + 44;
    if (!m.provider.empty())
    {
        c.text(kFontSmall, CARD_IN, y + 2, "REMOTE", C_FAINT);
        c.text(kFontBold, CARD_IN + 62, y, m.provider, C_TEXT, CARD_TEXT_W - 62);
        y += 24;
    }
    if (!m.entry.empty())
    {
        c.text(kFontSmall, CARD_IN, y + 2, "PATH", C_FAINT);
        drawLines(c, kFontBody, CARD_IN + 62, y, 17,
                  wrapText(kFontBody, m.entry, CARD_TEXT_W - 62, 3), C_TEXT);
    }

    const char *hint = m.cancelling   ? "Stopping the transfer."
                       : m.unattended ? "You can close the lid: it keeps going."
                                      : "The log above shows each step.";
    c.text(kFontSmall, CARD_IN, ROW2_Y - GAP - 22, hint, C_DIM, CARD_TEXT_W);
}

// A short card above the list of sides, which takes the rest.
static void drawConflictCard(Canvas &c, const BottomModel &m)
{
    int cardH = LIST_Y - 4 - CARD_Y;
    c.roundRect(CARD_X, CARD_Y, CARD_W, cardH, 10, C_PANEL);
    c.fill(CARD_X, CARD_Y + 7, 3, cardH - 14, C_WARN);
    // The sides by name when they fit the line, which two or three usually
    // do; the list below names them anyway.
    const std::vector<std::string> &s = m.conflictSides;
    std::string who = "Changed on ";
    for (size_t i = 0; i < s.size(); i++)
        who += (i == 0 ? "" : (i + 1 == s.size() ? " and " : ", ")) + s[i];
    who += ". Keep which?";
    if (s.empty() || textWidth(kFontSmall, who) > CARD_TEXT_W)
    {
        char count[64];
        snprintf(count, sizeof(count), "Changed on %d sides. Keep which?", (int)s.size());
        who = s.size() > 1 ? count : "Changed on both sides. Keep which?";
    }
    c.text(kFontSmall, CARD_IN, CARD_Y + 3, who, C_WARN, CARD_TEXT_W);
    std::vector<std::string> path = wrapText(kFontSmall, m.conflictPath, CARD_TEXT_W, 1);
    if (!path.empty())
        c.text(kFontSmall, CARD_IN, CARD_Y + 18, path[0], C_TEXT, CARD_TEXT_W);

    // As tall as the rows it holds, so two sides are not a half-empty box.
    int rows = (int)s.size() < CONFLICT_LIST_ROWS ? (int)s.size() : CONFLICT_LIST_ROWS;
    if (rows > 0)
        c.roundRect(COL_X, LIST_Y, COL_W, rows * LIST_ROW_H, 10, C_PANEL);
}

// Sides scrolled out of the list, above or below: a small arrow at that end.
static void drawConflictListMarks(Canvas &c, const BottomModel &m)
{
    int first = conflictListFirst(m), n = (int)m.conflictSides.size();
    int cx = COL_X + COL_W - 12;
    if (first > 0)
        c.triangle(cx, LIST_Y + 6, 5, -1, C_DIM);
    if (first + CONFLICT_LIST_ROWS < n)
        c.triangle(cx, LIST_Y + CONFLICT_LIST_ROWS * LIST_ROW_H - 6, 5, 1, C_DIM);
}


// ---------------------------------------------------------------------------
// The config problems at startup
// ---------------------------------------------------------------------------
static const int CONFIG_ROW_H = 14, CONFIG_ROWS_Y = CARD_Y + 34;

std::vector<ConfigIssueRow> configIssueRows(const BottomModel &m)
{
    std::vector<ConfigIssueRow> rows;
    for (auto &line : m.configIssueLines)
    {
        bool heading = !line.empty() && line[0] != ' ';
        // A gap above every problem but the first, so they read apart.
        if (heading && !rows.empty())
            rows.push_back({"", false});
        for (auto &part : wrapText(kFontSmall, line, CARD_TEXT_W, 4))
            rows.push_back({part, heading});
    }
    return rows;
}

int configScrollTo(const BottomModel &m, int rows, float fraction)
{
    int total = (int)configIssueRows(m).size();
    int maxTop = total > CONFIG_ISSUE_ROWS ? total - CONFIG_ISSUE_ROWS : 0;
    int top = fraction >= 0 ? (int)(maxTop * (fraction > 1 ? 1 : fraction) + 0.5f)
                            : m.configScroll + rows;
    return top < 0 ? 0 : (top > maxTop ? maxTop : top);
}

static void drawConfigIssuesCard(Canvas &c, const BottomModel &m)
{
    c.roundRect(CARD_X, CARD_Y, CARD_W, ROW2_Y - GAP - CARD_Y, 12, C_PANEL);
    c.fill(CARD_X, CARD_Y + 12, 3, ROW2_Y - GAP - CARD_Y - 24, C_WARN);
    char title[48];
    snprintf(title, sizeof(title), m.configIssueCount == 1 ? "1 problem in 3DSync.ini"
                                                          : "%d problems in 3DSync.ini",
             m.configIssueCount);
    c.text(kFontBold, CARD_IN, CARD_Y + 9, title, C_WARN, CARD_TEXT_W);

    std::vector<ConfigIssueRow> rows = configIssueRows(m);
    int top = configScrollTo(m, 0, -1);
    for (int i = 0; i < CONFIG_ISSUE_ROWS && top + i < (int)rows.size(); i++)
    {
        const ConfigIssueRow &row = rows[top + i];
        c.text(kFontSmall, CARD_IN, CONFIG_ROWS_Y + i * CONFIG_ROW_H, row.text,
               row.heading ? C_TEXT : C_DIM, CARD_TEXT_W);
    }
    // More above or below: the strip shows it too, but the card should not
    // look complete when it is not.
    int cx = CARD_X + CARD_W - 12;
    if (top > 0)
        c.triangle(cx, CONFIG_ROWS_Y - 4, 4, -1, C_DIM);
    if (top + CONFIG_ISSUE_ROWS < (int)rows.size())
        c.triangle(cx, CONFIG_ROWS_Y + CONFIG_ISSUE_ROWS * CONFIG_ROW_H + 2, 4, 1, C_DIM);
}

static void drawSaveLogCard(Canvas &c, const BottomModel &m)
{
    c.roundRect(CARD_X, CARD_Y, CARD_W, ROW2_Y - GAP - CARD_Y, 12, C_PANEL);
    c.text(kFontTitle, CARD_IN, CARD_Y + 8, m.debugRun ? "Save the debug log?" : "Save the log?",
           C_TEXT);
    char size[64];
    snprintf(size, sizeof(size), "%u KB captured", m.logKilobytes);
    c.text(kFontBody, CARD_IN, CARD_Y + 38, size, C_DIM, CARD_TEXT_W);
    drawLines(c, kFontBody, CARD_IN, CARD_Y + 64, 17,
              wrapText(kFontBody, "Tokens and passwords are masked, but save paths are not "
                       "\xE2\x80\x94 read it before sharing it.", CARD_TEXT_W, 3), C_TEXT);
    c.text(kFontSmall, CARD_IN, ROW2_Y - GAP - 22, "Saved to /3ds/3DSync/logs/", C_FAINT);
}

static void drawReviewCard(Canvas &c, const BottomModel &m)
{
    c.roundRect(CARD_X, CARD_Y, CARD_W, ROW2_Y - GAP - CARD_Y, 12, C_PANEL);
    c.text(kFontTitle, CARD_IN, CARD_Y + 8, "Ready to transfer", C_TEXT);
    char counts[64];
    snprintf(counts, sizeof(counts), "%d down, %d up", m.reviewDownloads, m.reviewUploads);
    c.text(kFontBold, CARD_IN, CARD_Y + 38, counts, C_TEXT, CARD_TEXT_W);
    drawLines(c, kFontBody, CARD_IN, CARD_Y + 64, 17,
              wrapText(kFontBody, "Every question is answered; the log above lists each "
                       "file. Nothing more will be asked.", CARD_TEXT_W, 3), C_TEXT);
    c.text(kFontSmall, CARD_IN, ROW2_Y - GAP - 22, "Then you can close the lid: it keeps going.",
           C_DIM, CARD_TEXT_W);
}

void drawBottom(Canvas &c, const BottomModel &m, const std::vector<Button> &buttons)
{
    c.resetClip();
    c.clear(C_BG);
    drawHeader(c, m);

    switch (m.mode)
    {
    case SCREEN_MENU: drawMenuCard(c, m); break;
    case SCREEN_RUNNING: drawRunningCard(c, m); break;
    case SCREEN_CONFLICT: drawConflictCard(c, m); break;
    case SCREEN_SAVE_LOG: drawSaveLogCard(c, m); break;
    case SCREEN_REVIEW: drawReviewCard(c, m); break;
    case SCREEN_CONFIG_ISSUES: drawConfigIssuesCard(c, m); break;
    case SCREEN_PATHS: drawPathsCard(c, m); break;
    }

    drawScrollTrack(c, m);
    for (auto &b : buttons)
    {
        if (b.key == K_DUP)
            drawArrowButton(c, b, m, -1);
        else if (b.key == K_DDOWN)
            drawArrowButton(c, b, m, 1);
        else
            drawButton(c, b, m);
    }
    if (conflictUsesList(m))
        drawConflictListMarks(c, m);
    if (m.mode == SCREEN_PATHS)
        drawPathListMarks(c, m);
}

// ---------------------------------------------------------------------------
// Top screen
// ---------------------------------------------------------------------------
void drawTop(Canvas &c, const TopModel &m, const LogBuffer &log, const LogScroll &scroll)
{
    c.resetClip();
    c.clear(C_BG);

    // Header: what this is, and where in it the view is.
    c.fill(0, 0, TOP_W, LOG_HEADER_H, C_BG2);
    c.fill(0, LOG_HEADER_H - 1, TOP_W, 1, C_LINE);
    int x = c.text(kFontBold, LOG_X, 2, "Log", C_TEXT);
    if (m.debugRun)
    {
        c.roundRect(x + 8, 4, 46, 13, 6, rgb(0x4A, 0x2F, 0x6E));
        c.textCentered(kFontSmall, x + 31, 4, "DEBUG", C_DEBUG);
    }

    size_t first = log.firstRow(), end = log.endRow(), top = scroll.top();
    char where[64];
    if (scroll.following())
    {
        c.circle(TOP_W - 52, 10, 3, m.busy ? C_GOOD : C_FAINT);
        c.text(kFontSmall, TOP_W - 44, 4, m.busy ? "live" : "end", C_DIM);
    }
    else
    {
        snprintf(where, sizeof(where), "%u\xE2\x80\x93%u of %u",
                 (unsigned)(top - first + 1),
                 (unsigned)(top - first + scroll.visibleRows() < end - first
                                ? top - first + scroll.visibleRows()
                                : end - first),
                 (unsigned)(end - first));
        c.textRight(kFontSmall, TOP_W - LOG_X, 4, where, C_DIM);
    }

    // Rows.
    Rect area = {0, LOG_HEADER_H + 2, TOP_W, TOP_H - LOG_HEADER_H - 2};
    c.setClip(area);
    for (int i = 0; i < scroll.visibleRows(); i++)
    {
        size_t n = top + i;
        if (n >= end)
            break;
        const LogRow &row = log.row(n);
        int y = LOG_HEADER_H + 2 + i * LOG_ROW_H - 1;
        int px = LOG_X;
        for (auto &cell : row)
        {
            if (cell.cp != ' ')
                c.glyph(kFontMono, cell.cp, px, y,
                        kLogColors[cell.color < 9 ? cell.color : 0]);
            px += LOG_ADVANCE;
        }
    }
    c.resetClip();

    // Scroll bar, only when there is somewhere to scroll.
    size_t total = end - first;
    if (total > (size_t)scroll.visibleRows())
    {
        int trackY = LOG_HEADER_H + 4, trackH = TOP_H - trackY - 4;
        int thumb = (int)(trackH * (size_t)scroll.visibleRows() / total);
        if (thumb < 12)
            thumb = 12;
        int pos = (int)((trackH - thumb) * (top - first) / (total - scroll.visibleRows()));
        c.roundRect(TOP_W - LOG_SCROLLBAR_W - 2, trackY + pos, LOG_SCROLLBAR_W, thumb, 2,
                    scroll.following() ? C_LINE : C_FAINT);
    }

    // Scrolled away while output kept coming: say so where the eye is.
    size_t unseen = scroll.following() ? 0 : scroll.unseenRows(log);
    if (unseen > 0)
    {
        char more[48];
        snprintf(more, sizeof(more), "%u new line%s below", (unsigned)unseen,
                 unseen == 1 ? "" : "s");
        int w = textWidth(kFontSmall, more) + 34;
        int px = (TOP_W - w) / 2, py = TOP_H - 24;
        c.roundRect(px, py, w, 18, 9, C_ACCENT);
        c.triangle(px + 14, py + 9, 5, 1, C_TEXT);
        c.text(kFontSmall, px + 24, py + 2, more, C_TEXT);
    }
}

} // namespace ui
