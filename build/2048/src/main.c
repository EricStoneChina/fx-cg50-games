/*
 * 2048 for Casio fx-CG50 (Prizm)
 *
 * Rebuilt to follow the official 2048 rules, using Gabriele Cirulli's
 * reference implementation (gabrielecirulli/2048, js/game_manager.js):
 *   - one key press = exactly one move: tiles slide as far as possible in
 *     the chosen direction and a tile created by a merge cannot merge again
 *     within the same move (no cascades);
 *   - a new tile (2 @ 90% / 4 @ 10%) spawns only after the board changed;
 *   - each merge adds the merged value to the score;
 *   - reaching 2048 shows the win overlay; the next arrow press keeps going;
 *   - game over only when there is no empty cell AND no mergeable pair;
 *   - the game autosaves to \fls0\G2048.DAT while the player pauses and on
 *     exit. G2048.BAK keeps the prior state during a DAT overwrite.
 *     Unreadable saves stay untouched for the whole session.
 *
 * Original Casio port: wjtje/2048-fx-cg-10-20-50 (AGPL v3).
 */

#include <fxcg/display.h>
#include <fxcg/keyboard.h>
#include <fxcg/rtc.h>
#include <fxcg/file.h>
#include <fxcg/system.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stddef.h>
#include <limits.h>
#include "sprite.h"

/* ------------------------------------------------------------------ */
/* Palette (RGB565, official 2048 colours)                             */
/* ------------------------------------------------------------------ */
#define PAGE_BG    0xe6fa
#define BOARD_BG   0xbd74 /* official #bbada0 */
#define CELL_EMPTY 0xce16 /* official #cdc1b4 */
#define TEXT_DARK  0x736c /* official #776e65 */
#define TEXT_LIGHT 0xffff

/* Two palettes. The official colours make 2 and 4 nearly identical on this
   LCD, so VIVID (the default) separates consecutive values clearly. */
static const color_t tileColorClassic[12] = {
    0xef3b, 0xef19, 0xf58f, 0xf4ac, 0xf3eb, 0xf2e7,
    0xee6e, 0xee6c, 0xee4a, 0xee27, 0xee05, 0x39c6
};
static const color_t tileColorVivid[12] = {
    0xf79c, 0xdd4b, 0xf467, 0xe325, 0xd1c5, 0xb123,
    0x8a35, 0x69d6, 0x3a96, 0x1c58, 0x1513, 0x29ea
};
/* 2 and 4 are light tiles and keep dark text in both palettes */
static const color_t tileTextColor[12] = {
    TEXT_DARK, TEXT_DARK, TEXT_LIGHT, TEXT_LIGHT, TEXT_LIGHT, TEXT_LIGHT,
    TEXT_LIGHT, TEXT_LIGHT, TEXT_LIGHT, TEXT_LIGHT, TEXT_LIGHT, TEXT_LIGHT
};

/* Persisted options, packed into SaveState.settings. */
#define OPT_VIVID         (1u << 0) /* 1 = vivid palette, 0 = official classic */
#define OPT_HOLD_REPEAT   (1u << 1) /* 1 = holding an arrow repeats the move   */
#define OPT_AUTOSAVE_EXIT (1u << 2) /* 1 = save only on exit / game end        */
#define OPT_CONFIRM_NEW   (1u << 3) /* 1 = SHIFT asks before wiping the game   */
#define OPT_DEFAULT       (OPT_VIVID | OPT_CONFIRM_NEW)
#define OPT_MASK          (OPT_VIVID | OPT_HOLD_REPEAT | OPT_AUTOSAVE_EXIT | OPT_CONFIRM_NEW)
#define MAX_TILE_VALUE    131072u /* largest supported tile on the 4x4 board */
/* Each tile accounts for at most 16 merge levels, across at most 16 cells. */
#define MAX_SCORE_VALUE   (MAX_TILE_VALUE * 16u * 16u)

static unsigned int options = OPT_DEFAULT;

static const color_t* tileColorTable(void) {
    return (options & OPT_VIVID) ? tileColorVivid : tileColorClassic;
}

/* ------------------------------------------------------------------ */
/* Game state                                                          */
/* ------------------------------------------------------------------ */
static int board[4][4];
static int score;
static int best;
static bool won;         /* a 2048 tile has been created */
static bool keepPlaying; /* win overlay dismissed, game continues */
static bool over;

/* One-step undo (the official game keeps a single undo step). A snapshot is
   committed before every accepted move, and undoing also revives a board
   that just ended the game. */
static int undoBoard[4][4];
static int undoScore;
static bool undoWon;
static bool undoKeepPlaying;
static bool undoAvailable;
static bool toastActive;     /* a transient message is on the board */
static unsigned int toastTicks;
static bool settingsOpen;

/* Save bookkeeping. Bfile writes trigger flash storage optimisation and show
   the OS busy cursor, so they must stay rare (see the minesweeper
   PersonalBest_flush notes: retrying Bfile every frame can hang the OS). */
static bool dirty;       /* RAM state newer than the last successful save */
static bool saveBroken;  /* a save failed: stop retrying during play */
static bool saveReadOnly; /* never replace an unverified file, even on EXIT */
static int movesSinceSave;

/* Cadence: during play the file is written only while the player pauses to
   think, never right after a move. RTC ticks are 128 Hz on this hardware. */
#define IDLE_SAVE_TICKS     256 /* ~2 s without input -> save */
#define RESTORE_GRACE_TICKS 96  /* ~0.75 s: a held key skips the restore */
#define MOVE_SAVE_LIMIT     50  /* bounded-loss checkpoint if never pausing */
#define HOLD_REPEAT_TICKS   24  /* ~190 ms between repeats while a key is held */
#define TOAST_TICKS         256 /* ~2 s before a transient message is erased */

/* ------------------------------------------------------------------ */
/* Drawing primitives                                                  */
/* ------------------------------------------------------------------ */
static void fillRect(int x, int y, int w, int h, color_t col) {
    if (x < 0 || y < 0 || x + w > LCD_WIDTH_PX || y + h > LCD_HEIGHT_PX) return;
    color_t* s = VRAM_ADDR;
    s += y * LCD_WIDTH_PX + x;
    while (h-- > 0) {
        for (int i = 0; i < w; i++) s[i] = col;
        s += LCD_WIDTH_PX;
    }
}

/* Filled rectangle with its four 2x2 corners trimmed: the closest thing to
   the official rounded tiles at this resolution. */
static void panel(int x, int y, int w, int h, color_t fill, color_t around) {
    fillRect(x, y, w, h, fill);
    fillRect(x, y, 2, 2, around);
    fillRect(x + w - 2, y, 2, 2, around);
    fillRect(x, y + h - 2, 2, 2, around);
    fillRect(x + w - 2, y + h - 2, 2, 2, around);
}

/* The LCD only shows what we push to it, so every redraw ends with a
   display update (the same pattern as the minesweeper main loop). */
static void drawSaveStatus(void);

static void present(void) {
    drawSaveStatus();
    Bdisp_PutDisp_DD();
}

/* ------------------------------------------------------------------ */
/* Tiny 3x5 font: A-Z, 0-9, '!', ':', '-', '+', '.'                    */
/* Each glyph = 5 rows, 3 bits per row (bit2 = left pixel).            */
/* ------------------------------------------------------------------ */
static const unsigned char FONT3x5[41][5] = {
    /* A-Z */
    {2, 5, 7, 5, 5}, {6, 5, 6, 5, 6}, {3, 4, 4, 4, 3}, {6, 5, 5, 5, 6},
    {7, 4, 6, 4, 7}, {7, 4, 6, 4, 4}, {3, 4, 5, 5, 3}, {5, 5, 7, 5, 5},
    {7, 2, 2, 2, 7}, {1, 1, 1, 5, 2}, {5, 6, 4, 6, 5}, {4, 4, 4, 4, 7},
    {5, 7, 7, 5, 5}, {6, 5, 5, 5, 5}, {7, 5, 5, 5, 7}, {7, 5, 7, 4, 4},
    {7, 5, 5, 7, 1}, {7, 5, 6, 5, 5}, {3, 4, 2, 1, 6}, {7, 2, 2, 2, 2},
    {5, 5, 5, 5, 7}, {5, 5, 5, 5, 2}, {5, 5, 7, 7, 5}, {5, 5, 2, 5, 5},
    {5, 5, 2, 2, 2}, {7, 1, 2, 4, 7},
    /* 0-9 */
    {7, 5, 5, 5, 7}, {2, 6, 2, 2, 7}, {7, 1, 7, 4, 7}, {7, 1, 3, 1, 7},
    {5, 5, 7, 1, 1}, {7, 4, 7, 1, 7}, {7, 4, 7, 5, 7}, {7, 1, 1, 2, 2},
    {7, 5, 7, 5, 7}, {7, 5, 7, 1, 7},
    /* ! : - + . */
    {2, 2, 2, 0, 2}, {0, 2, 0, 2, 0}, {0, 0, 7, 0, 0}, {0, 2, 7, 2, 0},
    {0, 0, 0, 0, 2}
};

static const unsigned char* glyphFor(char c) {
    if (c >= 'A' && c <= 'Z') return FONT3x5[c - 'A'];
    if (c >= '0' && c <= '9') return FONT3x5[26 + (c - '0')];
    switch (c) {
        case '!': return FONT3x5[36];
        case ':': return FONT3x5[37];
        case '-': return FONT3x5[38];
        case '+': return FONT3x5[39];
        case '.': return FONT3x5[40];
    }
    return 0; /* space or unknown -> blank */
}

static int textWidth(const char* s, int scale) {
    int n = 0;
    while (s[n] != '\0') n++;
    if (n == 0) return 0;
    return n * 4 * scale - scale;
}

static void drawText(int x, int y, const char* s, int scale, color_t fg) {
    for (int i = 0; s[i] != '\0'; i++) {
        const unsigned char* g = glyphFor(s[i]);
        if (g != 0) {
            for (int row = 0; row < 5; row++) {
                unsigned char bits = g[row];
                for (int c = 0; c < 3; c++) {
                    if (bits & (4 >> c)) {
                        fillRect(x + c * scale, y + row * scale, scale, scale, fg);
                    }
                }
            }
        }
        x += 4 * scale;
    }
}

static void drawTextCentered(int boxX, int boxW, int y, const char* s, int scale, color_t fg) {
    drawText(boxX + (boxW - textWidth(s, scale)) / 2, y, s, scale, fg);
}

/* ------------------------------------------------------------------ */
/* Layout                                                              */
/* ------------------------------------------------------------------ */
#define CELL_SIZE  38
#define CELL_PITCH 44
#define BOARD_X 12
#define BOARD_Y 26
#define BOARD_SIZE (4 * CELL_SIZE + 5 * (CELL_PITCH - CELL_SIZE)) /* 182 */

#define SCOREBOX_X 210
#define SCOREBOX_Y 58
#define SCOREBOX_W 82
#define SCOREBOX_H 54
#define BESTBOX_X  296

static int cellX(int c) { return BOARD_X + (CELL_PITCH - CELL_SIZE) + c * CELL_PITCH; }
static int cellY(int r) { return BOARD_Y + (CELL_PITCH - CELL_SIZE) + r * CELL_PITCH; }

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */
static int numToStr(int v, char* buf) {
    char tmp[12];
    int n = 0;
    if (v <= 0) { buf[0] = '0'; buf[1] = '\0'; return 1; }
    while (v > 0) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
    for (int i = 0; i < n; i++) buf[i] = tmp[n - 1 - i];
    buf[n] = '\0';
    return n;
}

static int colorIndexFor(int v) {
    int i = 0;
    while (v > 2 && i < 11) { v >>= 1; i++; }
    return i;
}

/* ------------------------------------------------------------------ */
/* Drawing                                                             */
/* ------------------------------------------------------------------ */
/* A board repaint clears transient text, including pixels in the grid gaps.
   The idle loop repaints after TOAST_TICKS if no input arrives. */
static void showToast(const char* text) {
    drawTextCentered(BOARD_X, BOARD_SIZE, 178, text, 2, TEXT_DARK);
    toastActive = true;
    toastTicks = RTC_GetTicks();
    present();
}

/* Native 8x16 digits shared by tiles and scores, with two blank rows at the
   top and bottom. Each row: bit7 = left pixel. */
static const unsigned char FONT8x16[10][16] = {
    {0x00,0x00,0x3C,0x7E,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x7E,0x3C,0x00,0x00}, /* 0 */
    {0x00,0x00,0x18,0x38,0x78,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x7E,0x7E,0x00,0x00}, /* 1 */
    {0x00,0x00,0x3C,0x7E,0x66,0x06,0x06,0x0C,0x18,0x30,0x60,0x60,0x7E,0x7E,0x00,0x00}, /* 2 */
    {0x00,0x00,0x3C,0x7E,0x06,0x06,0x1C,0x1C,0x06,0x06,0x06,0x66,0x7E,0x3C,0x00,0x00}, /* 3 */
    {0x00,0x00,0x06,0x0E,0x1E,0x36,0x66,0xC6,0xC6,0x7E,0x06,0x06,0x06,0x06,0x00,0x00}, /* 4 */
    {0x00,0x00,0x7E,0x7E,0x60,0x60,0x7C,0x7E,0x06,0x06,0x06,0x66,0x7E,0x3C,0x00,0x00}, /* 5 */
    {0x00,0x00,0x3C,0x7E,0x66,0x60,0x60,0x7C,0x7E,0x66,0x66,0x66,0x7E,0x3C,0x00,0x00}, /* 6 */
    {0x00,0x00,0x7E,0x7E,0x06,0x06,0x0C,0x0C,0x18,0x18,0x30,0x30,0x30,0x30,0x00,0x00}, /* 7 */
    {0x00,0x00,0x3C,0x7E,0x66,0x66,0x3C,0x7E,0x66,0x66,0x66,0x66,0x7E,0x3C,0x00,0x00}, /* 8 */
    {0x00,0x00,0x3C,0x7E,0x66,0x66,0x66,0x7E,0x3E,0x06,0x06,0x66,0x7E,0x3C,0x00,0x00}  /* 9 */
};

static void drawNumber(int x, int y, int width, int height, int v, color_t fg) {
    char buf[12];
    int n = numToStr(v, buf);
    /* Keep the native height; narrow long numbers to preserve a 1px digit gap. */
    int glyphWidth = (width - (n - 1)) / n;
    if (glyphWidth > 8) glyphWidth = 8;
    int pitch = glyphWidth + 1;
    int w = n * pitch - 1;
    int px = x + (width - w) / 2;
    int py = y + (height - 16) / 2;
    for (int i = 0; i < n; i++) {
        const unsigned char* g = FONT8x16[buf[i] - '0'];
        for (int col = 0; col < glyphWidth; col++) {
            int sourceCol = col * 8 / glyphWidth;
            for (int row = 0; row < 16; row++) {
                if (g[row] & (0x80 >> sourceCol)) {
                    fillRect(px + i * pitch + col, py + row, 1, 1, fg);
                }
            }
        }
    }
}

static void drawTileNumber(int x, int y, int v) {
    drawNumber(x, y, CELL_SIZE, CELL_SIZE, v, tileTextColor[colorIndexFor(v)]);
}

static void drawBoard(void) {
    toastActive = false; /* a repaint erases any transient message */
    panel(BOARD_X, BOARD_Y, BOARD_SIZE, BOARD_SIZE, BOARD_BG, PAGE_BG);
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            int x = cellX(c);
            int y = cellY(r);
            int v = board[r][c];
            if (v == 0) {
                panel(x, y, CELL_SIZE, CELL_SIZE, CELL_EMPTY, BOARD_BG);
            } else {
                panel(x, y, CELL_SIZE, CELL_SIZE, tileColorTable()[colorIndexFor(v)], BOARD_BG);
                drawTileNumber(x, y, v);
            }
        }
    }
}

static void drawScore(void) {
    fillRect(SCOREBOX_X + 4, SCOREBOX_Y + 24, SCOREBOX_W - 8, 24, BOARD_BG);
    drawNumber(SCOREBOX_X + 4, SCOREBOX_Y + 24, SCOREBOX_W - 8, 24, score, TEXT_LIGHT);
    fillRect(BESTBOX_X + 4, SCOREBOX_Y + 24, SCOREBOX_W - 8, 24, BOARD_BG);
    drawNumber(BESTBOX_X + 4, SCOREBOX_Y + 24, SCOREBOX_W - 8, 24, best, TEXT_LIGHT);
}

static void drawSaveStatus(void) {
    if (settingsOpen) {
        fillRect(0, 180, LCD_WIDTH_PX, 14, PAGE_BG);
        drawTextCentered(0, LCD_WIDTH_PX, 182,
                         saveBroken ? "NOT SAVED" : "ARROWS: CHANGE", 2,
                         saveBroken ? 0xc800 : TEXT_DARK);
    } else {
        fillRect(SCOREBOX_X, 116, LCD_WIDTH_PX - SCOREBOX_X, 10, PAGE_BG);
        if (saveBroken) drawText(SCOREBOX_X, 116, "NOT SAVED", 2, 0xc800);
    }
}

static void drawStaticFrame(void) {
    fillRect(0, 0, LCD_WIDTH_PX, LCD_HEIGHT_PX, PAGE_BG);
    drawText(SCOREBOX_X, BOARD_Y + 2, "2048", 4, TEXT_DARK);
    drawText(BESTBOX_X + SCOREBOX_W - textWidth("CASIO", 2), BOARD_Y + 8,
             "CASIO", 2, TEXT_DARK);

    panel(SCOREBOX_X, SCOREBOX_Y, SCOREBOX_W, SCOREBOX_H, BOARD_BG, PAGE_BG);
    panel(BESTBOX_X, SCOREBOX_Y, SCOREBOX_W, SCOREBOX_H, BOARD_BG, PAGE_BG);

    drawTextCentered(SCOREBOX_X, SCOREBOX_W, SCOREBOX_Y + 8, "SCORE", 2, TEXT_LIGHT);
    drawTextCentered(BESTBOX_X, SCOREBOX_W, SCOREBOX_Y + 8, "BEST", 2, TEXT_LIGHT);

    drawText(SCOREBOX_X, 132, "ARROWS", 2, TEXT_DARK);
    drawText(SCOREBOX_X, 148, "F1", 2, TEXT_DARK);
    drawText(SCOREBOX_X, 164, "F2", 2, TEXT_DARK);
    drawText(SCOREBOX_X, 180, "SHIFT", 2, TEXT_DARK);
    drawText(SCOREBOX_X, 196, "EXIT", 2, TEXT_DARK);
    drawText(270, 132, "MOVE", 2, TEXT_DARK);
    drawText(270, 148, "UNDO", 2, TEXT_DARK);
    drawText(270, 164, "SETTINGS", 2, TEXT_DARK);
    drawText(270, 180, "NEW GAME", 2, TEXT_DARK);
    drawText(270, 196, saveReadOnly ? "QUIT" : "SAVE+QUIT", 2, TEXT_DARK);
}

static void drawOverlay(bool winOverlay) {
    panel(30, 88, 146, 64, BOARD_BG, BOARD_BG);
    if (winOverlay) {
        drawTextCentered(30, 146, 96, "YOU WIN!", 3, TEXT_LIGHT);
        drawTextCentered(30, 146, 118, "PRESS ARROWS TO", 2, TEXT_LIGHT);
        drawTextCentered(30, 146, 132, "KEEP GOING", 2, TEXT_LIGHT);
    } else {
        drawTextCentered(30, 146, 96, "GAME OVER", 3, TEXT_LIGHT);
        char msg[24];
        const char* prefix = "SCORE: ";
        char* p = msg;
        while (*prefix != '\0') *p++ = *prefix++;
        p += numToStr(score, p);
        *p = '\0';
        drawTextCentered(30, 146, 118, msg, 2, TEXT_LIGHT);
        drawTextCentered(30, 146, 132, "SHIFT: NEW GAME", 2, TEXT_LIGHT);
    }
}

/* ------------------------------------------------------------------ */
/* Save / restore (\fls0\G2048.DAT and \fls0\G2048.BAK)               */
/* ------------------------------------------------------------------ */
#define SAVE_MAGIC   0x32303438u /* "2048" */
#define SAVE_VERSION 2u
#define SAVE_VERSION_LEGACY 1u
#define BACKUP_MAGIC 0x47384231u /* G8B1 */
#define BACKUP_COMMITTED 0x444f4e45u /* DONE */
#define BFILE_ENTRY_NOT_FOUND (-1)

typedef struct {
    unsigned int magic;
    unsigned int version;
    unsigned int score;
    unsigned int best;
    unsigned int won;
    unsigned int keepPlaying;
    unsigned int settings; /* option bits; 0 in legacy version-1 files */
    unsigned int board[16];
} SaveState; /* 92 bytes: proven fine for direct read and write here */

typedef enum {
    SAVE_MISSING, SAVE_VALID, SAVE_UNREADABLE, SAVE_SKIPPED, SAVE_CLEARED
} SaveResult;

/* Keep the v1/v2 DAT format. Mark the backup committed only after DAT
   closes successfully. Even a short write can look like a valid board. */
typedef struct {
    unsigned int magic;
    SaveState previous;
    unsigned int checksum;
    /* Last so a short rewrite cannot re-arm the previous backup. */
    unsigned int committed;
} SaveBackup;

typedef struct {
    const char *path;
    int size;
    bool exists;
} SaveFile;

static SaveFile gameFile = {"\\\\fls0\\G2048.DAT", sizeof(SaveState), false};
static SaveFile backupFile = {"\\\\fls0\\G2048.BAK", sizeof(SaveBackup), false};

/* Bfile buffers, including the create-size argument, live in static RAM. */
static SaveState saveBuf, nextSave;
static SaveBackup backup;
static unsigned short savePath[32];
static size_t createSize;
static bool pendingWrite;

static unsigned int backupChecksum(void) {
    const unsigned char *bytes = (const unsigned char *)&backup;
    unsigned int hash = 2166136261u;
    for (size_t i = 0; i < offsetof(SaveBackup, checksum); i++)
        hash = (hash ^ bytes[i]) * 16777619u;
    return hash;
}

/* Write a whole record or just its final commit word. Bfile returns the
   resulting file position, including the offset, on a successful write. */
static bool writeRecord(SaveFile *file, const void *data, int offset) {
    Bfile_StrToName_ncpy(savePath, file->path, 32);
    if (!file->exists) {
        /* Only create a missing file. Never delete or recreate an entry. */
        createSize = (size_t)file->size;
        if (Bfile_CreateEntry_OS(savePath, CREATEMODE_FILE, &createSize) < 0) return false;
        file->exists = true;
    }
    int handle = Bfile_OpenFile_OS(savePath, READWRITE, 0);
    if (handle < 0) return false;
    const unsigned char *start = (const unsigned char *)data + offset;
    bool ok = Bfile_GetFileSize_OS(handle) == file->size &&
              Bfile_SeekFile_OS(handle, offset) == offset &&
              Bfile_WriteFile_OS(handle, start, file->size - offset) == file->size;
    if (Bfile_CloseFile_OS(handle) < 0) ok = false;
    return ok;
}

static bool finishSave(void) {
    if (!writeRecord(&gameFile, &nextSave, 0)) return false;
    if (backupFile.exists) {
        backup.committed = BACKUP_COMMITTED;
        if (!writeRecord(&backupFile, &backup, offsetof(SaveBackup, committed))) return false;
    }
    saveBuf = nextSave;
    pendingWrite = false;
    return true;
}

/* The 2048 add-in links libfxcg without libc. Compare the same bytes
   that would be written to DAT without depending on libc's memcmp. */
static bool matchesCurrentSave(const SaveState *candidate) {
    const unsigned char *current = (const unsigned char *)&saveBuf;
    const unsigned char *next = (const unsigned char *)candidate;
    for (size_t i = 0; i < sizeof saveBuf; i++)
        if (current[i] != next[i]) return false;
    return true;
}

static bool saveWriteState(int savedScore, const int src[4][4], bool savedWon, bool savedKeepPlaying) {
    /* On an explicit retry, finish the interrupted DAT before reusing its
       only good backup. The player may have made more moves since then. */
    if (pendingWrite && !finishSave()) return false;
    SaveState* s = &nextSave;
    s->magic = SAVE_MAGIC;
    s->version = SAVE_VERSION;
    s->score = (unsigned int)savedScore;
    s->best = (unsigned int)best;
    s->won = savedWon ? 1u : 0u;
    s->keepPlaying = savedKeepPlaying ? 1u : 0u;
    s->settings = options;
    for (int i = 0; i < 16; i++) s->board[i] = (unsigned int)src[i / 4][i % 4];

    if (gameFile.exists) {
        if (matchesCurrentSave(s)) return true;
        backup.committed = 0;
        backup.magic = BACKUP_MAGIC;
        backup.previous = saveBuf;
        backup.checksum = backupChecksum();
        if (!writeRecord(&backupFile, &backup, 0)) return false;
    }
    pendingWrite = true;
    return finishSave();
}

static void persist(void) {
    if (saveReadOnly) return;
    bool wasBroken = saveBroken;
    bool ok;
    if (over) {
        /* official behaviour: clear the saved game, keep the best score */
        int empty[4][4] = {{0}};
        ok = saveWriteState(0, empty, false, false);
    } else {
        ok = saveWriteState(score, board, won, keepPlaying);
    }
    if (ok) {
        dirty = false;
        saveBroken = false;
        movesSinceSave = 0;
    } else {
        /* One-shot on failure: hammering Bfile every move can hang the OS. */
        saveBroken = true;
    }
    if (saveBroken != wasBroken) present();
}

/* On-screen stage marker: if a Bfile call ever hangs again, the last step
   shown on screen names the offending syscall. */
static void diag(const char* step) {
    fillRect(BOARD_X + 6, BOARD_Y + BOARD_SIZE / 2 + 24, BOARD_SIZE - 12, 14, BOARD_BG);
    drawTextCentered(BOARD_X, BOARD_SIZE, BOARD_Y + BOARD_SIZE / 2 + 26, step, 2, TEXT_LIGHT);
    Bdisp_PutDisp_DD();
}

static SaveResult readRecord(SaveFile *file, void *data) {
    file->exists = false;
    Bfile_StrToName_ncpy(savePath, file->path, 32);
    int handle = Bfile_OpenFile_OS(savePath, READ, 0);
    if (handle == BFILE_ENTRY_NOT_FOUND) return SAVE_MISSING;
    if (handle < 0) return SAVE_UNREADABLE;
    file->exists = true;
    bool ok = Bfile_GetFileSize_OS(handle) == file->size &&
              Bfile_ReadFile_OS(handle, data, file->size, 0) == file->size;
    if (Bfile_CloseFile_OS(handle) < 0) ok = false;
    return ok ? SAVE_VALID : SAVE_UNREADABLE;
}

static bool supportedSave(const SaveState *s) {
    return s->magic == SAVE_MAGIC &&
           (s->version == SAVE_VERSION || s->version == SAVE_VERSION_LEGACY);
}

static bool validSave(const SaveState *s) {
    if (!supportedSave(s)) return false;
    if (s->score > MAX_SCORE_VALUE || s->best > INT_MAX || s->best < s->score) return false;
    if (s->won > 1 || s->keepPlaying > 1 || (s->keepPlaying && !s->won)) return false;
    if (s->version == SAVE_VERSION && (s->settings & ~OPT_MASK)) return false;
    bool hasWinningTile = false;
    for (int i = 0; i < 16; i++) {
        unsigned int v = s->board[i];
        if (v != 0 && (v < 2 || v > MAX_TILE_VALUE || (v & (v - 1)))) return false;
        if (v >= 2048) hasWinningTile = true;
    }
    return (s->won != 0) == hasWinningTile;
}

static SaveResult saveLoad(bool restoreGame) {
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) board[r][c] = 0;
    score = 0;
    best = 0;
    won = false;
    keepPlaying = false;
    over = false;
    options = OPT_DEFAULT;
    pendingWrite = false;

    diag("STEP 1 OPEN");
    SaveResult primary = readRecord(&gameFile, &saveBuf);
    saveReadOnly = primary == SAVE_UNREADABLE;
    if (primary == SAVE_VALID && !supportedSave(&saveBuf)) {
        saveReadOnly = true;
        return SAVE_UNREADABLE;
    }
    diag("STEP 2 BACKUP");
    SaveResult saved = readRecord(&backupFile, &backup);
    diag("STEP 3 DONE");

    bool validBackup = saved == SAVE_VALID && backup.magic == BACKUP_MAGIC &&
                       backup.checksum == backupChecksum() && validSave(&backup.previous);
    if (saved != SAVE_MISSING && !validBackup) saveReadOnly = true;
    if (validBackup && (primary == SAVE_MISSING || backup.committed != BACKUP_COMMITTED)) {
        /* A pending backup also covers an interrupted DAT that now reads
           short. Restore only in RAM and keep both files untouched. */
        saveBuf = backup.previous;
        saveReadOnly = true;
    } else if (primary != SAVE_VALID) {
        return saveReadOnly ? SAVE_UNREADABLE : SAVE_MISSING;
    }
    if (!validSave(&saveBuf)) {
        saveReadOnly = true;
        return SAVE_UNREADABLE;
    }

    /* legacy version-1 files carry no settings word: keep the defaults */
    if (saveBuf.version == SAVE_VERSION) options = saveBuf.settings;
    best = (int)saveBuf.best;
    if (!restoreGame) return SAVE_SKIPPED;
    bool hasGame = false;
    for (int i = 0; i < 16; i++) {
        board[i / 4][i % 4] = (int)saveBuf.board[i];
        if (saveBuf.board[i]) hasGame = true;
    }
    if (!hasGame) return SAVE_CLEARED;
    score = (int)saveBuf.score;
    won = saveBuf.won != 0;
    keepPlaying = saveBuf.keepPlaying != 0;
    return SAVE_VALID;
}

/* ------------------------------------------------------------------ */
/* Official 2048 game logic (mirrors js/game_manager.js)               */
/* ------------------------------------------------------------------ */
static void spawnRandomTile(void) {
    int emptyRow[16];
    int emptyCol[16];
    int count = 0;
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            if (board[r][c] == 0) {
                emptyRow[count] = r;
                emptyCol[count] = c;
                count++;
            }
        }
    }
    if (count == 0) return;
    int index = rand() % count;
    board[emptyRow[index]][emptyCol[index]] = (rand() % 10 == 9) ? 4 : 2; /* 90% 2, 10% 4 */
}

static bool movesAvailable(void) {
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            if (board[r][c] == 0) return true;
            if (c < 3 && board[r][c] == board[r][c + 1]) return true;
            if (r < 3 && board[r][c] == board[r + 1][c]) return true;
        }
    }
    return false;
}

/* Slide one line toward index 0: compress the tiles, then merge equal
   neighbours starting from the edge. A tile created by a merge cannot merge
   again within the same move (official "mergedFrom" rule). */
static bool slideLine(int line[4]) {
    int out[4] = {0, 0, 0, 0};
    bool merged[4] = {false, false, false, false};
    int pos = 0;
    for (int i = 0; i < 4; i++) {
        if (line[i] == 0) continue;
        if (pos > 0 && out[pos - 1] == line[i] && !merged[pos - 1]) {
            out[pos - 1] *= 2;
            merged[pos - 1] = true;
            score += out[pos - 1];
            if (out[pos - 1] == 2048) won = true;
        } else {
            out[pos] = line[i];
            pos++;
        }
    }
    bool moved = false;
    for (int i = 0; i < 4; i++) {
        if (line[i] != out[i]) moved = true;
        line[i] = out[i];
    }
    return moved;
}

/* One key press = one move. Returns true when the board changed; only then
   a new tile spawns and the game-over check runs. */
static bool doMove(int dir) { /* 0 up, 1 right, 2 down, 3 left */
    if (over || (won && !keepPlaying)) return false;
    bool moved = false;
    for (int r = 0; r < 4; r++) {
        int line[4];
        for (int i = 0; i < 4; i++) {
            switch (dir) {
                case 0: line[i] = board[i][r]; break;     /* up    */
                case 1: line[i] = board[r][3 - i]; break; /* right */
                case 2: line[i] = board[3 - i][r]; break; /* down  */
                case 3: line[i] = board[r][i]; break;     /* left  */
            }
        }
        bool lineMoved = slideLine(line);
        if (lineMoved) moved = true;
        for (int i = 0; i < 4; i++) {
            switch (dir) {
                case 0: board[i][r] = line[i]; break;
                case 1: board[r][3 - i] = line[i]; break;
                case 2: board[3 - i][r] = line[i]; break;
                case 3: board[r][i] = line[i]; break;
            }
        }
    }
    if (!moved) return false;
    if (score > best) best = score;
    spawnRandomTile();
    if (!movesAvailable()) over = true;
    return true;
}

static void newGame(void) {
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) board[r][c] = 0;
    score = 0;
    won = false;
    keepPlaying = false;
    over = false;
    spawnRandomTile();
    spawnRandomTile();
    drawStaticFrame();
    drawBoard();
    drawScore();
    present();
    undoAvailable = false; /* a fresh game has nothing to undo */
    dirty = true;
    persist();
}

/* Restore the position from before the last accepted move. Single step only
   (official 2048 behaviour) and it also clears a game-over state. */
static void undoApply(void) {
    if (!undoAvailable) {
        showToast("NOTHING TO UNDO");
        return;
    }
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) board[r][c] = undoBoard[r][c];
    score = undoScore;
    won = undoWon;
    keepPlaying = undoKeepPlaying;
    over = false;          /* undoing the losing move revives the game */
    undoAvailable = false; /* one step only */
    dirty = true;          /* the undone position is what gets saved next */
    drawBoard();
    drawScore();
    present();
}

/* ------------------------------------------------------------------ */
/* Input: PRGM_GetKey, the non-blocking keyscan the minesweeper uses and */
/* the only input path proven on this device. GetKeyWait_OS was removed  */
/* after the STEP diagnostics showed it hanging once filesystem calls    */
/* had run. It returns a KEY_PRGM_* code, or 0 while nothing is pressed. */
/* ------------------------------------------------------------------ */
static int readKey(void) {
    OS_InnerWait_ms(10);
    return PRGM_GetKey();
}

static void waitKeyRelease(void) {
    unsigned int released = 0;
    bool quiet = false;
    /* A single empty scan must not re-arm the key used to close a dialog. */
    while (1) {
        int key = readKey();
        unsigned int now = RTC_GetTicks();
        if (key != 0) quiet = false;
        else if (!quiet) {
            released = now;
            quiet = true;
        } else if ((unsigned int)(now - released) >= 2) return;
    }
}

#include "../../common/main_menu.h"

/* ------------------------------------------------------------------ */
/* Settings page (F2)                                                  */
/* ------------------------------------------------------------------ */
#define SETTING_COUNT 4

static const char* settingLabel(int i) {
    switch (i) {
        case 0: return "COLORS";
        case 1: return "HOLD REPEAT";
        case 2: return "AUTOSAVE";
        default: return "NEW GAME ASK";
    }
}

static const char* settingValue(int i) {
    switch (i) {
        case 0: return (options & OPT_VIVID) ? "VIVID" : "CLASSIC";
        case 1: return (options & OPT_HOLD_REPEAT) ? "ON" : "OFF";
        case 2: return (options & OPT_AUTOSAVE_EXIT) ? "EXIT ONLY" : "ON PAUSE";
        default: return (options & OPT_CONFIRM_NEW) ? "ON" : "OFF";
    }
}

static void settingToggle(int i) {
    switch (i) {
        case 0: options ^= OPT_VIVID; break;
        case 1: options ^= OPT_HOLD_REPEAT; break;
        case 2: options ^= OPT_AUTOSAVE_EXIT; break;
        default: options ^= OPT_CONFIRM_NEW; break;
    }
}

static void settingsDraw(int cursor) {
    fillRect(0, 0, LCD_WIDTH_PX, LCD_HEIGHT_PX, PAGE_BG);
    drawTextCentered(0, LCD_WIDTH_PX, 12, "SETTINGS", 3, TEXT_DARK);
    for (int i = 0; i < SETTING_COUNT; i++) {
        int y = 56 + i * 28;
        const char* label = settingLabel(i);
        const char* value = settingValue(i);
        if (i == cursor) panel(14, y - 7, LCD_WIDTH_PX - 28, 24, BOARD_BG, PAGE_BG);
        drawText(28, y, label, 2, i == cursor ? TEXT_LIGHT : TEXT_DARK);
        drawText(LCD_WIDTH_PX - 28 - textWidth(value, 2), y, value, 2,
                 i == cursor ? TEXT_LIGHT : TEXT_DARK);
    }
    drawTextCentered(0, LCD_WIDTH_PX, 198, "EXIT: BACK TO GAME", 2, TEXT_DARK);
    present();
}

static void settingsPage(void) {
    settingsOpen = true;
    int cursor = 0;
    /* seed with the key still held that opened this page, otherwise that
       same press closes it again instantly */
    int lastKey = readKey();
    settingsDraw(cursor);
    while (1) {
        int key = readKey();
        if (key == 0) { lastKey = 0; continue; }
        if (key == lastKey) continue;
        lastKey = key;

        if (key == KEY_PRGM_EXIT || key == KEY_PRGM_MENU || key == KEY_PRGM_F2) {
            waitKeyRelease();
            break;
        }
        if (key == KEY_PRGM_UP) {
            cursor = (cursor + SETTING_COUNT - 1) % SETTING_COUNT;
            settingsDraw(cursor);
        } else if (key == KEY_PRGM_DOWN) {
            cursor = (cursor + 1) % SETTING_COUNT;
            settingsDraw(cursor);
        } else if (key == KEY_PRGM_LEFT || key == KEY_PRGM_RIGHT || key == KEY_PRGM_RETURN) {
            settingToggle(cursor);
            settingsDraw(cursor);
            dirty = true;  /* options live in the save file */
            persist();     /* write now so a reset keeps the choice */
        }
    }
    /* back to the board, repainted with the (possibly new) palette */
    settingsOpen = false;
    drawStaticFrame();
    drawBoard();
    drawScore();
    if (over) drawOverlay(false);
    else if (won && !keepPlaying) drawOverlay(true);
    present();
}

/* Returns true when the player confirms wiping the current game. */
static bool confirmNewGame(void) {
    panel(46, 88, 148, 60, BOARD_BG, BOARD_BG);
    drawTextCentered(46, 148, 96, "NEW GAME?", 3, TEXT_LIGHT);
    drawTextCentered(46, 148, 118, "EXE: YES", 2, TEXT_LIGHT);
    drawTextCentered(46, 148, 132, "EXIT: NO", 2, TEXT_LIGHT);
    present();
    /* seed with the key still held that opened the dialog */
    int lastKey = readKey();
    while (1) {
        int key = readKey();
        if (key == 0) { lastKey = 0; continue; }
        if (key == lastKey) continue;
        lastKey = key;
        if (key == KEY_PRGM_RETURN || key == KEY_PRGM_EXIT || key == KEY_PRGM_MENU) {
            waitKeyRelease();
            return key == KEY_PRGM_RETURN;
        }
    }
}

/* One key event inside the game. */
static void gameKeyEvent(int key) {
    if (key == KEY_PRGM_EXIT || key == KEY_PRGM_MENU) {
        if (dirty || saveBroken) persist();
        waitKeyRelease();
        /* Returning from main leaves the OS with an add-in it cannot resume. */
        openMainMenu();
        drawStaticFrame();
        drawBoard();
        drawScore();
        if (over) drawOverlay(false);
        else if (won && !keepPlaying) drawOverlay(true);
        present();
        waitKeyRelease();
        return;
    }
    if (key == KEY_PRGM_SHIFT) {
        bool wipe = true;
        if (options & OPT_CONFIRM_NEW) wipe = confirmNewGame();
        if (wipe) {
            newGame();
        } else {
            drawBoard();
            drawScore();
            if (over) drawOverlay(false);
            else if (won && !keepPlaying) drawOverlay(true);
            present();
        }
        return;
    }
    if (key == KEY_PRGM_F1) {
        undoApply();
        return;
    }
    if (key == KEY_PRGM_F2) {
        settingsPage();
        return;
    }

    int dir = -1;
    if (key == KEY_PRGM_UP) dir = 0;
    else if (key == KEY_PRGM_RIGHT) dir = 1;
    else if (key == KEY_PRGM_DOWN) dir = 2;
    else if (key == KEY_PRGM_LEFT) dir = 3;
    if (dir < 0) return;

    /* snapshot the pre-move position so F1 can undo exactly one step */
    int preBoard[4][4];
    int preScore = score;
    bool preWon = won;
    bool preKeepPlaying = keepPlaying;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) preBoard[r][c] = board[r][c];

    /* official win overlay: the next arrow press keeps playing */
    bool dismissedWinOverlay = false;
    if (won && !keepPlaying) {
        keepPlaying = true;
        dismissedWinOverlay = true;
    }

    bool moved = doMove(dir);
    if (!moved && !dismissedWinOverlay) return;

    /* commit the snapshot only when something actually changed */
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) undoBoard[r][c] = preBoard[r][c];
    undoScore = preScore;
    undoWon = preWon;
    undoKeepPlaying = preKeepPlaying;
    undoAvailable = true;

    dirty = true;
    movesSinceSave++;
    drawBoard();
    drawScore();
    if (over) {
        drawOverlay(false);
    } else if (won && !keepPlaying) {
        drawOverlay(true);
    }
    /* Terminal states also save in EXIT ONLY mode; automatic writes stop on failure. */
    if (!saveBroken && (over || (won && !keepPlaying) ||
        (!(options & OPT_AUTOSAVE_EXIT) && movesSinceSave >= MOVE_SAVE_LIMIT))) {
        persist();
    }
    present();
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */
int main(void) {
    EnableStatusArea(3);
    Bdisp_EnableColor(1);
    srand((unsigned int)RTC_GetTicks());

    /* Paint before reading storage. The startup choice replaces only the board;
       saved best and options are loaded for both choices. */
    drawStaticFrame();
    drawBoard();
    drawScore();
    drawTextCentered(BOARD_X, BOARD_SIZE, BOARD_Y + BOARD_SIZE / 2 - 22, "RESTORING...", 3, TEXT_DARK);
    drawTextCentered(BOARD_X, BOARD_SIZE, BOARD_Y + BOARD_SIZE / 2 + 4, "ANY KEY = NEW GAME", 2, TEXT_DARK);
    present();

    unsigned int graceStart = RTC_GetTicks();
    bool skipRestore = false;
    while ((unsigned int)(RTC_GetTicks() - graceStart) < RESTORE_GRACE_TICKS) {
        if (readKey() != 0) { skipRestore = true; break; }
    }

    SaveResult loaded = saveLoad(!skipRestore);
    bool resumed = loaded == SAVE_VALID;
    saveBroken = saveReadOnly;
    if (resumed && !movesAvailable()) {
        /* the restored board was already dead: show game over and clear */
        over = true;
        dirty = true;
    }
    if (!resumed) {
        spawnRandomTile();
        spawnRandomTile();
        dirty = true;
    }
    drawStaticFrame();
    drawBoard();
    drawScore();
    if (over) drawOverlay(false);
    else if (won && !keepPlaying) drawOverlay(true);
    present();

    /* seed with any key still held (e.g. the one that skipped the restore) */
    int lastKey = readKey();
    unsigned int lastActivity = RTC_GetTicks();
    unsigned int lastEvent = lastActivity;
    while (1) {
        int key = readKey();
        unsigned int now = RTC_GetTicks();

        bool arrow = key == KEY_PRGM_UP || key == KEY_PRGM_RIGHT ||
                     key == KEY_PRGM_DOWN || key == KEY_PRGM_LEFT;
        bool holdRepeat = arrow && (key == lastKey) &&
                          (options & OPT_HOLD_REPEAT) &&
                          ((unsigned int)(now - lastEvent) >= HOLD_REPEAT_TICKS);

        if (key != 0 && (key != lastKey || holdRepeat)) {
            lastEvent = now;
            lastActivity = now;
            lastKey = key;
            gameKeyEvent(key);
            continue;
        }
        if (key == 0) lastKey = 0;

        /* erase a transient message ~2 s after it appeared */
        if (toastActive && (unsigned int)(now - toastTicks) >= TOAST_TICKS) {
            drawBoard();
            drawScore();
            if (over) drawOverlay(false);
            else if (won && !keepPlaying) drawOverlay(true);
            present();
        }

        /* idle: ~2 s without input is the safe moment to write flash */
        if (!(options & OPT_AUTOSAVE_EXIT) && dirty && !saveBroken &&
            (unsigned int)(now - lastActivity) >= IDLE_SAVE_TICKS) {
            persist();
            lastActivity = now;
        }
    }
    return 0;
}
