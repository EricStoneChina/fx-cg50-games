#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <setjmp.h>
#include <stdint.h>

/* Exercise EXIT and MENU without jumping into the calculator ROM. */
#define CG50_GAMES_MAIN_MENU_H
static int menu_calls;
static void openMainMenu(void) { menu_calls++; }

#define main cg2048_main
#ifndef GAME_SOURCE
#define GAME_SOURCE "../build/2048/src/main.c"
#endif
#include GAME_SOURCE
#undef main

static void check_failed(const char *condition, int line) {
    fprintf(stderr, "FAIL line %d: %s\n", line, condition);
    exit(EXIT_FAILURE);
}
#undef assert
#define assert(condition) ((condition) ? (void)0 : check_failed(#condition, __LINE__))

static color_t frame[LCD_WIDTH_PX * LCD_HEIGHT_PX];
static color_t reference_frame[LCD_WIDTH_PX * LCD_HEIGHT_PX];
static SaveState disk;
static SaveBackup disk_backup;
static int backup_exists, backup_writes, backup_limit, backup_close_error, commits, commit_limit;
static int disk_exists, write_calls, fail_writes, key_mode, key_calls;
static int write_limit, close_error, wait_calls;
static int open_error, create_calls, write_opens, file_size;
static int write_offset;
static int read_size = sizeof(SaveState);
static unsigned int ticks;
static int startup_run;
static jmp_buf startup_stop;
static int interrupt_handle;
static jmp_buf power_loss;

void EnableStatusArea(int n) { (void)n; }
void Bdisp_EnableColor(int n) { (void)n; }
void Bdisp_PutDisp_DD(void) {}
void OS_InnerWait_ms(int ms) { assert(ms == 10); wait_calls++; }
int RTC_GetTicks(void) {
    if (startup_run && ticks > 700) longjmp(startup_stop, 1);
    return (int)++ticks;
}
int PRGM_GetKey(void) {
    key_calls++;
    if (key_mode == 1 && key_calls == 1) return KEY_PRGM_RETURN;
    if (key_mode == 2 && key_calls == 1) return KEY_PRGM_SHIFT;
    if (key_mode == 2 && key_calls == 2) return KEY_PRGM_EXIT;
    if (key_mode == 3 && key_calls == 2) return KEY_PRGM_RETURN;
    if (key_mode == 4 && key_calls == 2) return KEY_PRGM_RIGHT;
    if (key_mode == 4 && key_calls == 3) return KEY_PRGM_EXIT;
    return 0;
}
void Bfile_StrToName_ncpy(unsigned short *dest, const char *src, size_t n) {
    size_t i = 0;
    for (; i + 1 < n && src[i]; i++) dest[i] = (unsigned char)src[i];
    dest[i] = 0;
}
static int file_handle(const unsigned short *name) {
    unsigned short path[32];
    Bfile_StrToName_ncpy(path, "\\\\fls0\\G2048.DAT", 32);
    if (!memcmp(name, path, sizeof("\\\\fls0\\G2048.DAT") * sizeof(*path))) return 1;
    Bfile_StrToName_ncpy(path, "\\\\fls0\\G2048.BAK", 32);
    assert(!memcmp(name, path, sizeof("\\\\fls0\\G2048.BAK") * sizeof(*path)));
    return 2;
}
int Bfile_OpenFile_OS(const unsigned short *name, int mode, int zero) {
    assert(zero == 0 && (mode == READ || mode == READWRITE));
    if (mode == READWRITE) write_opens++;
    if (file_handle(name) == 2) return backup_exists ? 2 : -1;
    if (open_error) return open_error;
    return disk_exists ? 1 : -1;
}
int Bfile_CreateEntry_OS(const unsigned short *name, int mode, size_t *size) {
    assert(mode == CREATEMODE_FILE);
    create_calls++;
    if (file_handle(name) == 2) {
        if (backup_exists) return -13;
        assert(*size == sizeof disk_backup);
        backup_exists = 1;
        return 0;
    }
    if (disk_exists) return -13;
    assert(*size == sizeof disk);
    disk_exists = 1;
    return 0;
}
int Bfile_GetFileSize_OS(int handle) {
    return handle == 2 ? (int)sizeof disk_backup : file_size;
}
int Bfile_CloseFile_OS(int handle) {
    return (handle == 2 ? backup_close_error : close_error) ? -1 : 0;
}
int Bfile_SeekFile_OS(int handle, int pos) {
    assert(!pos || (handle == 2 && pos == offsetof(SaveBackup, committed)));
    write_offset = pos;
    return pos;
}
int Bfile_ReadFile_OS(int handle, void *buf, int size, int pos) {
    assert(pos == 0);
    if (handle == 2) {
        assert(size == sizeof disk_backup);
        memcpy(buf, &disk_backup, sizeof disk_backup);
        return size;
    }
    assert(size == sizeof disk);
    if (read_size > 0) memcpy(buf, &disk, (size_t)read_size);
    return read_size;
}
int Bfile_WriteFile_OS(int handle, const void *buf, int size) {
    if (handle == 2) {
        if (size == sizeof disk_backup.committed) {
            assert(write_offset == offsetof(SaveBackup, committed));
            commits++;
            int count = commit_limit >= 0 ? commit_limit : size;
            assert(count <= size);
            memcpy(&disk_backup.committed, buf, (size_t)count);
            if (interrupt_handle == 3) longjmp(power_loss, 1);
            return write_offset + count;
        }
        backup_writes++;
        assert(!write_offset && size == sizeof disk_backup);
        int count = backup_limit >= 0 ? backup_limit : size;
        assert(count <= size);
        memcpy(&disk_backup, buf, (size_t)count);
        if (interrupt_handle == handle) longjmp(power_loss, 1);
        return count;
    }
    write_calls++;
    if (fail_writes) return -1;
    assert(!write_offset && size == sizeof disk);
    int count = write_limit >= 0 ? write_limit : size;
    assert(count <= size);
    memcpy(&disk, buf, (size_t)count);
    if (interrupt_handle == handle) longjmp(power_loss, 1);
    return count;
}

static void reset_ram(void) {
    memset(board, 0, sizeof board);
    memset(undoBoard, 0, sizeof undoBoard);
    memset(&saveBuf, 0, sizeof saveBuf);
    memset(&nextSave, 0, sizeof nextSave);
    memset(&backup, 0, sizeof backup);
    saveReadOnly = gameFile.exists = backupFile.exists = pendingWrite = false;
    memset(frame, 0, sizeof frame);
    VRAM_ADDR = frame;
    score = best = undoScore = 0;
    won = keepPlaying = over = undoWon = undoKeepPlaying = false;
    dirty = saveBroken = undoAvailable = toastActive = false;
    settingsOpen = false;
    movesSinceSave = 0;
    options = OPT_DEFAULT;
    write_calls = fail_writes = key_mode = key_calls = 0;
    backup_writes = backup_close_error = commits = 0;
    backup_limit = commit_limit = -1;
    menu_calls = open_error = create_calls = write_opens = write_offset = 0;
    file_size = sizeof disk;
    startup_run = interrupt_handle = 0;
    ticks = 0;
    read_size = sizeof(SaveState);
    write_limit = -1;
    close_error = wait_calls = 0;
    srand(7);
}

static void reset_state(void) {
    memset(&disk, 0, sizeof disk);
    memset(&disk_backup, 0, sizeof disk_backup);
    disk_exists = backup_exists = 0;
    reset_ram();
}

static void prepare_disk(void) {
    disk_exists = 1;
    disk.magic = SAVE_MAGIC;
    disk.version = SAVE_VERSION;
    disk.best = 777777;
    disk.score = 100;
    disk.settings = OPT_VIVID | OPT_AUTOSAVE_EXIT | OPT_CONFIRM_NEW;
    disk.board[0] = disk.board[1] = 2;
}

static int frame_difference(void) {
    int n = 0;
    for (int i = 0; i < LCD_WIDTH_PX * LCD_HEIGHT_PX; i++)
        if (frame[i] != reference_frame[i]) n++;
    return n;
}

static void dump_frame(const char *name) {
    FILE *f = fopen(name, "wb");
    assert(f);
    fprintf(f, "P6\n%d %d\n255\n", LCD_WIDTH_PX, LCD_HEIGHT_PX);
    for (int i = 0; i < LCD_WIDTH_PX * LCD_HEIGHT_PX; i++) {
        unsigned int p = frame[i];
        unsigned char rgb[3] = {((p >> 11) & 31) * 255 / 31,
                               ((p >> 5) & 63) * 255 / 63, (p & 31) * 255 / 31};
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
}

static void run_startup(bool skip) {
    key_mode = skip ? 1 : 0;
    startup_run = 1;
    if (!setjmp(startup_stop)) cg2048_main();
    startup_run = 0;
}

static void assert_fresh_board(void) {
    int count = 0;
    for (int i = 0; i < 16; i++) {
        int value = board[i / 4][i % 4];
        assert(value == 0 || value == 2 || value == 4);
        if (value) count++;
    }
    assert(count == 2 && score == 0 && !won && !keepPlaying && !over);
}

static void assert_restored(const SaveState *expected) {
    assert(score == (int)expected->score && best == (int)expected->best);
    assert(options == (expected->version == SAVE_VERSION_LEGACY ? OPT_DEFAULT : expected->settings));
    assert(won == expected->won && keepPlaying == expected->keepPlaying);
    for (int i = 0; i < 16; i++) assert(board[i / 4][i % 4] == (int)expected->board[i]);
}

static void test_normal_saves(void) {
    reset_state();
    assert(saveLoad(true) == SAVE_MISSING);
    run_startup(false);
    assert_fresh_board();
    assert(write_calls == 1 && create_calls == 1 && !backup_writes && !dirty && !saveBroken);
    assert_restored(&disk);
    gameKeyEvent(KEY_PRGM_EXIT);
    assert(menu_calls == 1 && write_calls == 1 && !backup_writes);
    reset_ram();
    run_startup(false);
    assert_restored(&disk);
    assert(!write_opens && !create_calls);

    reset_state(); prepare_disk();
    assert(saveLoad(false) == SAVE_SKIPPED);
    assert(saveLoad(true) == SAVE_VALID);
    key_mode = 3;
    gameKeyEvent(KEY_PRGM_SHIFT);
    assert_fresh_board();
    assert(best == 777777 && options == 13 && write_calls == 1 && backup_writes == 1 && commits == 1);
    assert(!dirty && !saveBroken);
    assert_restored(&disk);
    reset_ram();
    run_startup(false);
    assert_restored(&disk);
    assert(!saveReadOnly && !write_opens);

    reset_state(); prepare_disk();
    disk.version = SAVE_VERSION_LEGACY;
    disk.settings = 0;
    run_startup(false);
    gameKeyEvent(KEY_PRGM_LEFT);
    assert(dirty && !write_calls);
    gameKeyEvent(KEY_PRGM_MENU);
    assert(menu_calls == 1 && write_calls == 1 && backup_writes == 1);
    assert(disk.version == SAVE_VERSION && disk.score == 104 && disk.best == 777777);
    assert(disk_backup.previous.version == SAVE_VERSION_LEGACY);
    reset_ram();
    run_startup(false);
    assert_restored(&disk);
    assert(!saveBroken && !write_opens);

    /* An entry appeared after startup. Failed exclusive creation cannot
       turn into permission to open the other file for writing. */
    reset_state();
    assert(saveLoad(true) == SAVE_MISSING);
    prepare_disk();
    SaveState original = disk;
    dirty = true;
    persist();
    gameKeyEvent(KEY_PRGM_EXIT);
    assert(saveBroken && !write_opens && !memcmp(&disk, &original, sizeof disk));
}

static void test_power_loss(int handle, int cut, bool replace_backup) {
    reset_state(); prepare_disk();
    assert(saveLoad(true) == SAVE_VALID);
    if (replace_backup) {
        score = 104;
        board[0][1] = 16;
        dirty = true;
        persist();
        assert(!saveBroken && !dirty && backup_exists && commits == 1);
        reset_ram();
        assert(saveLoad(true) == SAVE_VALID);
    }
    SaveState original = disk;
    score = 128;
    board[0][0] = 8; /* All later bytes can match despite a short write. */
    dirty = true;
    interrupt_handle = handle;
    if (handle == 1) write_limit = cut;
    if (handle == 2) backup_limit = cut;
    if (handle == 3) commit_limit = cut;
    if (!setjmp(power_loss)) {
        persist();
        assert(0); /* must interrupt inside WriteFile, before CloseFile */
    }
    assert(backup_writes == 1 && write_calls == (handle != 2) && commits == (handle == 3));
    SaveState interrupted = disk;
    SaveBackup interrupted_backup = disk_backup;
    reset_ram();
    run_startup(false);
    if (handle == 2) assert(!memcmp(&interrupted, &original, sizeof disk));
    assert_restored(&original);
    if (handle != 2) {
        assert(saveReadOnly && saveBroken);
        gameKeyEvent(KEY_PRGM_RIGHT);
        assert(dirty);
    }
    gameKeyEvent(KEY_PRGM_EXIT);
    assert(menu_calls == 1 && !create_calls && !write_opens);
    assert(!memcmp(&interrupted, &disk, sizeof disk));
    assert(!memcmp(&interrupted_backup, &disk_backup, sizeof disk_backup));
}

static void test_backup_failures(void) {
    for (int close = 0; close < 2; close++) {
        reset_state(); prepare_disk();
        SaveState original = disk;
        assert(saveLoad(true) == SAVE_VALID);
        options = OPT_DEFAULT;
        movesSinceSave = MOVE_SAVE_LIMIT - 1;
        if (close) backup_close_error = 1;
        else backup_limit = sizeof disk_backup / 2;
        gameKeyEvent(KEY_PRGM_LEFT);
        gameKeyEvent(KEY_PRGM_RIGHT);
        assert(saveBroken && dirty && !write_calls && backup_writes == 1);
        assert(!memcmp(&original, &disk, sizeof disk));
        backup_close_error = 0;
        backup_limit = -1;
        gameKeyEvent(KEY_PRGM_EXIT);
        assert(!saveBroken && !dirty && write_calls == 1 && backup_writes == 2);
        assert_restored(&disk);
    }
    disk_backup.checksum ^= 1;
    SaveBackup corrupt = disk_backup;
    reset_ram();
    run_startup(false);
    assert_restored(&disk);
    assert(saveReadOnly && saveBroken);
    gameKeyEvent(KEY_PRGM_EXIT);
    assert(!write_opens && !create_calls && !memcmp(&corrupt, &disk_backup, sizeof corrupt));

    /* DAT closed successfully, but only half of the commit word landed. */
    reset_state(); prepare_disk();
    SaveState original = disk;
    assert(saveLoad(true) == SAVE_VALID);
    gameKeyEvent(KEY_PRGM_LEFT);
    commit_limit = 2;
    persist();
    assert(dirty && saveBroken && write_calls == 1 && commits == 1);
    SaveState interrupted = disk;
    reset_ram();
    file_size = sizeof disk / 2;
    run_startup(false);
    assert_restored(&original);
    assert(saveReadOnly && saveBroken);
    gameKeyEvent(KEY_PRGM_EXIT);
    assert(!write_opens && !memcmp(&interrupted, &disk, sizeof disk));

    /* Retrying after further play must keep the newer moves. */
    reset_state(); prepare_disk();
    assert(saveLoad(true) == SAVE_VALID);
    gameKeyEvent(KEY_PRGM_LEFT);
    write_limit = 12;
    persist();
    assert(saveBroken && dirty && write_calls == 1 && !commits);
    int before[4][4];
    memcpy(before, board, sizeof before);
    gameKeyEvent(KEY_PRGM_RIGHT);
    assert(memcmp(before, board, sizeof before) && write_calls == 1 && backup_writes == 1);
    write_limit = -1;
    gameKeyEvent(KEY_PRGM_EXIT);
    assert(!saveBroken && !dirty);
    assert_restored(&disk);
    reset_ram();
    run_startup(false);
    assert_restored(&disk);
    assert(!write_opens && !saveBroken);
}

static void test_protected_save(int fixture, bool skip) {
    reset_state(); prepare_disk();
    switch (fixture) {
        case 0: disk.board[0] = 3; break;
        case 1: disk.board[0] = 0xffffffffu; break;
        case 2: disk.board[0] = 1; break;
        case 3: disk.board[0] = 262144; break;
        case 4: disk.score = 0x80000000u; break;
        case 5: disk.best = 0xffffffffu; break;
        case 6: disk.best = 99; break;
        case 7: disk.won = 2; break;
        case 8: disk.keepPlaying = 1; break;
        case 9: disk.settings = 16; break;
        case 10: disk.magic = 0; break;
        case 11: disk.version = 3; break;
        case 12: read_size = sizeof disk - 1; break;
        case 13: disk.won = 1; break;
        case 14: disk.board[0] = 2048; break;
        case 15: disk.score = disk.best = INT_MAX; break;
        case 16: read_size = -1; break;
        case 17: read_size = 0; break;
        case 18: close_error = 1; break;
        case 19: open_error = -8; break;
        case 20: file_size--; break;
        case 21: file_size++; break;
        case 22: file_size = -1; break;
    }
    SaveState original = disk;
    run_startup(skip);
    assert_fresh_board();
    assert(best == 0 && options == OPT_DEFAULT);
    assert(!memcmp(&original, &disk, sizeof disk));
    assert(dirty && saveBroken && saveReadOnly && !write_opens && !write_calls && !create_calls);

    /* A transient fault clearing must not authorize a later overwrite. */
    open_error = close_error = 0;
    read_size = file_size = sizeof disk;
    gameKeyEvent(KEY_PRGM_EXIT);
    key_calls = 0; key_mode = 4;
    gameKeyEvent(KEY_PRGM_F2);
    assert(options == (OPT_DEFAULT ^ OPT_VIVID));
    key_calls = 0; key_mode = 3;
    gameKeyEvent(KEY_PRGM_SHIFT);
    assert_fresh_board();
    board[0][0] = board[0][1] = 1024;
    movesSinceSave = MOVE_SAVE_LIMIT - 1;
    gameKeyEvent(KEY_PRGM_LEFT);
    assert(won);
    gameKeyEvent(KEY_PRGM_MENU);
    assert(menu_calls == 2 && dirty && saveBroken);
    assert(!write_opens && !write_calls && !create_calls);
    assert(!memcmp(&original, &disk, sizeof disk));
    if (fixture == 12 || fixture >= 16) {
        reset_ram();
        run_startup(false);
        assert_restored(&original);
        assert(!write_opens && !saveReadOnly && !saveBroken);
    }
}

int main(void) {
    for (int encoded = 0; encoded < 2401; encoded++) {
        reset_state();
        int n = encoded, input[4], packed[4], expected[4] = {0};
        int count = 0, output = 0, expected_score = 0;
        for (int i = 0; i < 4; i++) {
            int digit = n % 7; n /= 7;
            input[i] = digit ? 1 << digit : 0;
            if (input[i]) packed[count++] = input[i];
        }
        for (int i = 0; i < count; i++) {
            int value = packed[i];
            if (i + 1 < count && value == packed[i + 1]) {
                value *= 2; i++; expected_score += value;
            }
            expected[output++] = value;
        }
        bool changed = memcmp(input, expected, sizeof input) != 0;
        assert(slideLine(input) == changed);
        assert(!memcmp(input, expected, sizeof input) && score == expected_score);
    }
    puts("PASS independent merge oracle: 2401 line states");

    for (int failure = 0; failure < 3; failure++) {
        reset_state(); prepare_disk();
        assert(saveLoad(true) == SAVE_VALID);
        board[0][1] = 4;
        board[0][0] = 2; dirty = true;
        if (failure == 0) write_limit = sizeof disk - 4;
        if (failure == 1) close_error = 1;
        if (failure == 2) fail_writes = 1;
        drawStaticFrame(); drawBoard(); drawScore(); present();
        memcpy(reference_frame, frame, sizeof frame);
        persist();
        assert(dirty && saveBroken && write_calls == 1 && frame_difference() > 0);
        dump_frame("save_failure.ppm");
        present();
        assert(frame_difference() > 0 && write_calls == 1);
        write_limit = -1; close_error = fail_writes = 0;
        persist();
        assert(!dirty && !saveBroken && write_calls == 2 && frame_difference() == 0);
    }
    reset_state();
    assert(readKey() == 0 && wait_calls == 1);
    puts("PASS short-write/close/write failures stay dirty, show warning and recover; input yields");

    reset_state(); prepare_disk();
    run_startup(false);
    assert(best == 777777 && options == 13 && score == 100 && write_calls == 0);
    assert(board[0][0] == 2 && board[0][1] == 2);

    reset_state(); prepare_disk();
    run_startup(true);
    assert_fresh_board();
    assert(best == 777777 && options == 13 && dirty && write_calls == 0);
    persist();
    assert(disk.best == 777777 && disk.settings == 13 && disk.score == 0);
    puts("PASS startup: resume and new-game choice preserve best/options");

    reset_state();
    board[0][0] = board[0][1] = 2;
    movesSinceSave = 49;
    fail_writes = 1;
    gameKeyEvent(KEY_PRGM_LEFT);
    assert(saveBroken && write_calls == 1);
    gameKeyEvent(KEY_PRGM_RIGHT);
    gameKeyEvent(KEY_PRGM_LEFT);
    assert(write_calls == 1 && movesSinceSave == 52 && dirty);
    board[0][0] = board[0][1] = 1024;
    board[0][2] = board[0][3] = 0;
    gameKeyEvent(KEY_PRGM_LEFT);
    assert(won && write_calls == 1);
    persist(); /* An explicit save may retry after an automatic failure. */
    assert(write_calls == 2);
    puts("PASS save failure: automatic retries stop; explicit save can retry");

    reset_state();
    board[0][0] = board[0][1] = 2;
    movesSinceSave = 49;
    options |= OPT_AUTOSAVE_EXIT;
    gameKeyEvent(KEY_PRGM_LEFT);
    assert(write_calls == 0 && !over && !won && dirty);

    reset_state();
    board[0][0] = board[0][1] = 2;
    movesSinceSave = 49;
    gameKeyEvent(KEY_PRGM_LEFT);
    assert(write_calls == 1 && !dirty && movesSinceSave == 0);

    reset_state();
    board[0][0] = board[0][1] = 1024;
    options |= OPT_AUTOSAVE_EXIT;
    gameKeyEvent(KEY_PRGM_LEFT);
    assert(won && write_calls == 1 && disk.won == 1);

    reset_state();
    const int losing_board[4][4] = {
        {2, 4, 8, 8}, {4, 8, 32, 64},
        {8, 16, 64, 128}, {16, 32, 128, 256}
    };
    memcpy(board, losing_board, sizeof board);
    options |= OPT_AUTOSAVE_EXIT;
    gameKeyEvent(KEY_PRGM_LEFT);
    assert(over && write_calls == 1 && disk.score == 0 && disk.best == 16);
    for (int i = 0; i < 16; i++) assert(disk.board[i] == 0);
    puts("PASS save mode: exit-only skips checkpoints; win/game-over still save");

    for (unsigned int setting = 0; setting < 16; setting++) {
        reset_state(); prepare_disk();
        disk.settings = setting;
        run_startup(false);
        assert(options == setting && score == 100 && best == 777777);
    }
    reset_state(); prepare_disk();
    disk.version = SAVE_VERSION_LEGACY;
    disk.settings = 0;
    run_startup(false);
    assert(options == OPT_DEFAULT && best == 777777 && score == 100);

    reset_state(); prepare_disk();
    memset(disk.board, 0, sizeof disk.board);
    disk.score = 0;
    run_startup(false);
    assert_fresh_board();
    assert(options == 13 && best == 777777);

    for (int continued = 0; continued < 2; continued++) {
        reset_state(); prepare_disk();
        disk.board[0] = 131072;
        disk.won = 1;
        disk.keepPlaying = continued;
        run_startup(false);
        assert(board[0][0] == 131072 && won && keepPlaying == continued);
    }
    puts("PASS valid saves: all options, legacy, cleared board, win and continuation");

    test_normal_saves();
    puts("PASS missing, idle save, resume, confirmed SHIFT, v1 upgrade, MENU and create conflict");
    for (int replace = 0; replace < 2; replace++) {
        for (int cut = 0; cut < (int)sizeof disk; cut++) test_power_loss(1, cut, replace);
        for (int cut = 0; cut < (int)sizeof disk_backup; cut++) test_power_loss(2, cut, replace);
        for (int cut = 0; cut < (int)sizeof disk_backup.committed; cut++) test_power_loss(3, cut, replace);
    }
    printf("PASS immediate restart, first and reused backup: 2 x (%d DAT + %d BAK + %d commit cuts)\n",
           (int)sizeof disk, (int)sizeof disk_backup, (int)sizeof disk_backup.committed);
    test_backup_failures();
    puts("PASS backup failures, interrupted commit, truncated DAT, explicit retry after new moves");

    for (int fixture = 0; fixture < 23; fixture++) {
        test_protected_save(fixture, false);
        test_protected_save(fixture, true);
    }
    puts("PASS 23 protected saves: idle, skip, EXIT, settings, SHIFT, win and MENU preserve bytes");

    reset_state();
    for (int i = 0; i < 16; i++) board[i / 4][i % 4] = 2 << (i % 6);
    drawStaticFrame(); drawBoard(); drawScore();
    memcpy(reference_frame, frame, sizeof frame);
    key_mode = 2;
    gameKeyEvent(KEY_PRGM_SHIFT);
    assert(frame_difference() == 0);
    dump_frame("cancel_dialog_fixed.ppm");

    undoAvailable = false;
    gameKeyEvent(KEY_PRGM_F1);
    drawBoard(); drawScore();
    assert(frame_difference() == 0);
    drawOverlay(true);
    drawBoard(); drawScore();
    assert(frame_difference() == 0);
    puts("PASS redraw: cancel, toast and win overlay leave zero residual pixels");

    for (int value = 2; value <= 131072; value *= 2) {
        reset_state();
        drawTileNumber(cellX(0), cellY(0), value);
        int pixels = 0;
        for (int y = 0; y < LCD_HEIGHT_PX; y++)
            for (int x = 0; x < LCD_WIDTH_PX; x++)
                if (frame[y * LCD_WIDTH_PX + x]) {
                    assert(x >= cellX(0) && x < cellX(0) + CELL_SIZE);
                    assert(y >= cellY(0) && y < cellY(0) + CELL_SIZE);
                    pixels++;
                }
        assert(pixels > 0);
    }
    reset_state();
    board[0][0] = 8192; board[0][1] = 16384;
    board[0][2] = 65536; board[0][3] = 131072;
    drawStaticFrame(); drawBoard(); drawScore();
    dump_frame("large_tiles_fixed.ppm");
    puts("PASS tile rendering: all 17 supported values fit inside their cells");

    const int displayed_scores[] = {0, 1024, MAX_SCORE_VALUE, INT_MAX};
    for (int fixture = 0; fixture < 4; fixture++) {
        reset_state();
        drawStaticFrame(); drawBoard();
        memcpy(reference_frame, frame, sizeof frame);
        score = fixture < 3 ? displayed_scores[fixture] : displayed_scores[2];
        best = displayed_scores[fixture];
        drawScore();
        int score_pixels = 0, best_pixels = 0;
        for (int y = 0; y < LCD_HEIGHT_PX; y++) {
            for (int x = 0; x < LCD_WIDTH_PX; x++) {
                if (frame[y * LCD_WIDTH_PX + x] == reference_frame[y * LCD_WIDTH_PX + x]) continue;
                assert(y >= SCOREBOX_Y + 20 && y < SCOREBOX_Y + SCOREBOX_H - 2);
                if (x > SCOREBOX_X && x < SCOREBOX_X + SCOREBOX_W - 1) score_pixels++;
                else {
                    assert(x > BESTBOX_X && x < BESTBOX_X + SCOREBOX_W - 1);
                    best_pixels++;
                }
            }
        }
        assert(score_pixels > 0 && best_pixels > 0);
        score = best = 0;
        drawScore();
        memcpy(reference_frame, frame, sizeof frame);
        drawStaticFrame(); drawBoard(); drawScore();
        assert(frame_difference() == 0);
    }
    puts("PASS score rendering: full score range stays in its cards; shrinking clears old digits");
    puts("2048 repair regression passed");
    return 0;
}
