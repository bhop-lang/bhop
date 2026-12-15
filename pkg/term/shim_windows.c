/* Windows console adapter for pkg/term. VT input lets the console translate
 * navigation keys and mouse reports into the same sequences as a Unix tty. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <errno.h>
#include <io.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static HANDLE raw_input, raw_output;
static DWORD saved_input, saved_output;
static UINT saved_cp;
static int alt_screen, mouse, paste, cleanup_registered;

static HANDLE fd_handle(int fd) {
    return (HANDLE)_get_osfhandle(fd);
}

int32_t bhop_term_isatty(int32_t fd) {
    DWORD mode;
    return GetConsoleMode(fd_handle(fd), &mode) != 0;
}

int32_t bhop_term_size(int32_t fd, uint16_t *cols, uint16_t *rows) {
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (GetConsoleScreenBufferInfo(fd_handle(fd), &info)) {
        *cols = (uint16_t)(info.srWindow.Right - info.srWindow.Left + 1);
        *rows = (uint16_t)(info.srWindow.Bottom - info.srWindow.Top + 1);
        return 0;
    }
    const char *c = getenv("COLUMNS"), *r = getenv("LINES");
    long w = c ? strtol(c, NULL, 10) : 0, h = r ? strtol(r, NULL, 10) : 0;
    if (w <= 0 || w > UINT16_MAX || h <= 0 || h > UINT16_MAX) return -ENOTTY;
    *cols = (uint16_t)w;
    *rows = (uint16_t)h;
    return 0;
}

int32_t bhop_term_write_all(int32_t fd, const uint8_t *buf, int32_t len) {
    HANDLE handle = fd_handle(fd);
    while (len > 0) {
        DWORD wrote;
        if (!WriteFile(handle, buf, (DWORD)len, &wrote, NULL) || !wrote) return -EIO;
        buf += wrote;
        len -= wrote;
    }
    return 0;
}

void bhop_term_set_alt_screen_flag(int32_t active) { alt_screen = active; }
void bhop_term_set_mouse_flag(int32_t active) { mouse = active; }
void bhop_term_set_paste_flag(int32_t active) { paste = active; }

int32_t bhop_term_suspend(void) { return -ENOTSUP; }

/* Unconsumed UTF-8 bytes and key repeats can span caller buffers. */
static char pending[8]; /* One UTF-8 scalar or CSI-u Shift+Enter. */
static int pending_len, pending_off, repeats;
static WCHAR high_surrogate;

int32_t bhop_term_raw_leave(void) {
    int result = 0;
    if (raw_output) {
        if (!SetConsoleOutputCP(saved_cp)) result = -EIO;
        if (!SetConsoleMode(raw_output, saved_output)) result = -EIO;
        raw_output = NULL;
    }
    if (raw_input) {
        if (!SetConsoleMode(raw_input, saved_input)) result = -EIO;
        raw_input = NULL;
    }
    pending_len = pending_off = repeats = high_surrogate = 0;
    return result;
}

static void cleanup(void) {
    const char *seq[] = {mouse ? "\033[?1006l\033[?1002l\033[?1000l" : "",
                         paste ? "\033[?2004l" : "", alt_screen ? "\033[?25h\033[?1049l" : ""};
    for (unsigned i = 0; i < 3; i++)
        bhop_term_write_all(1, (const uint8_t *)seq[i], (int32_t)strlen(seq[i]));
    alt_screen = mouse = paste = 0;
    bhop_term_raw_leave();
}

int32_t bhop_term_raw_enter(int32_t fd) {
    if (raw_input) return 0;
    HANDLE in = fd_handle(fd), out = fd_handle(1);
    if (!GetConsoleMode(in, &saved_input)) return -ENOTTY;
    if (!cleanup_registered) {
        if (atexit(cleanup)) return -ENOMEM;
        cleanup_registered = 1;
    }
    DWORD mode = (saved_input | ENABLE_EXTENDED_FLAGS | ENABLE_WINDOW_INPUT |
                  ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_MOUSE_INPUT) &
                 ~(ENABLE_PROCESSED_INPUT | ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_QUICK_EDIT_MODE);
    if (!SetConsoleMode(in, mode)) return -EIO;
    raw_input = in;
    if (GetConsoleMode(out, &saved_output)) {
        saved_cp = GetConsoleOutputCP();
        raw_output = out;
        if (!saved_cp || !SetConsoleMode(out, saved_output | ENABLE_PROCESSED_OUTPUT |
                                         ENABLE_VIRTUAL_TERMINAL_PROCESSING) || !SetConsoleOutputCP(CP_UTF8)) {
            bhop_term_raw_leave();
            return -EIO;
        }
    }
    return 0;
}

static int read_redirected(HANDLE h, uint8_t *buf, int cap, int timeout, ULONGLONG start) {
    if (GetFileType(h) == FILE_TYPE_PIPE) {
        for (;;) {
            DWORD avail;
            if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL))
                return GetLastError() == ERROR_BROKEN_PIPE ? 0 : -(10 + EIO);
            if (avail) break;
            ULONGLONG elapsed = GetTickCount64() - start;
            if (timeout >= 0 && elapsed >= (DWORD)timeout) return -1;
            DWORD delay = timeout < 0 ? 10 : (DWORD)timeout - (DWORD)elapsed;
            Sleep(delay < 10 ? delay : 10);
        }
    }
    DWORD count;
    if (!ReadFile(h, buf, (DWORD)cap, &count, NULL))
        return GetLastError() == ERROR_BROKEN_PIPE ? 0 : -(10 + EIO);
    return (int)count;
}

int32_t bhop_term_read_input(int32_t fd, uint8_t *buf, int32_t cap, int32_t timeout) {
    if (!buf || cap <= 0) return -(10 + EINVAL);
    HANDLE in = fd_handle(fd);
    ULONGLONG start = GetTickCount64();
    DWORD mode;
    if (!GetConsoleMode(in, &mode)) return read_redirected(in, buf, cap, timeout, start);
    int used = 0;
    for (;;) {
        while (repeats && used < cap) {
            /* Keep a whole scalar together when it fits in a fresh buffer. */
            if (used && !pending_off && pending_len > cap - used) return used;
            buf[used++] = (uint8_t)pending[pending_off++];
            if (pending_off == pending_len) { pending_off = 0; repeats--; }
        }
        if (used == cap) return used;
        ULONGLONG elapsed = GetTickCount64() - start;
        DWORD wait = used ? 0 : timeout < 0 ? INFINITE :
                     elapsed < (DWORD)timeout ? (DWORD)timeout - (DWORD)elapsed : 0;
        DWORD rc = WaitForSingleObject(in, wait);
        if (rc == WAIT_TIMEOUT) return used ? used : -1;
        if (rc != WAIT_OBJECT_0) return -(10 + EIO);
        INPUT_RECORD rec;
        DWORD count;
        if (!PeekConsoleInputW(in, &rec, 1, &count) || !count) return -(10 + EIO);
        if (used && rec.EventType == WINDOW_BUFFER_SIZE_EVENT) return used;
        if (!ReadConsoleInputW(in, &rec, 1, &count) || !count) return -(10 + EIO);
        if (rec.EventType == WINDOW_BUFFER_SIZE_EVENT) return -2;
        if (rec.EventType != KEY_EVENT) continue;
        KEY_EVENT_RECORD key = rec.Event.KeyEvent;
        WCHAR ch = key.uChar.UnicodeChar;
        if (!key.bKeyDown && !(key.wVirtualKeyCode == VK_MENU && ch)) continue;
        if (key.wVirtualKeyCode == VK_RETURN && (key.dwControlKeyState & SHIFT_PRESSED)) {
            static const char shifted[] = "\033[13;2u";
            memcpy(pending, shifted, sizeof shifted - 1);
            pending_len = sizeof shifted - 1;
            repeats = key.wRepeatCount;
            continue;
        }
        if (!ch && !(key.wVirtualKeyCode == VK_SPACE &&
                     (key.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)))) continue;
        if (ch >= 0xd800 && ch <= 0xdbff) { high_surrogate = ch; continue; }
        WCHAR pair[2] = {high_surrogate, ch};
        int paired = high_surrogate && ch >= 0xdc00 && ch <= 0xdfff;
        high_surrogate = 0;
        pending_len = WideCharToMultiByte(CP_UTF8, 0, paired ? pair : &ch,
                                         paired ? 2 : 1, pending, sizeof pending, NULL, NULL);
        if (!pending_len) return -(10 + EIO);
        repeats = key.wRepeatCount;
    }
}
#endif
