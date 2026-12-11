#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include "bhop_rt.h"
#pragma comment(lib, "ws2_32.lib")

static SOCKET peer = INVALID_SOCKET;

int open_loopback(void)
{
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data))
        return -1;
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int size = sizeof addr;
    if (bind(listener, (struct sockaddr *)&addr, size) || listen(listener, 1) ||
        getsockname(listener, (struct sockaddr *)&addr, &size))
        return -1;
    peer = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (connect(peer, (struct sockaddr *)&addr, size))
        return -1;
    SOCKET client = accept(listener, NULL, NULL);
    closesocket(listener);
    int fd = bhop_win_socket_adopt(client);
    if (fd < 0) {
        closesocket(client);
        return fd;
    }
    return bhop_win_socket_borrow(fd) == client ? fd : -1;
}

bool send_byte(void) { return send(peer, "x", 1, 0) == 1; }
void close_peer(void) { closesocket(peer); WSACleanup(); }

bool console_test(void)
{
    /* The driver launches this process with its own hidden console. */
    HANDLE h = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    int fd = _open_osfhandle((intptr_t)h, _O_BINARY);
    intptr_t q = bhop_poll_open();
    uintptr_t token;
    int32_t err;
    DWORD mode, count;
    INPUT_RECORD key = { .EventType = KEY_EVENT };
    key.Event.KeyEvent.bKeyDown = TRUE;
    key.Event.KeyEvent.wRepeatCount = 1;
    key.Event.KeyEvent.uChar.UnicodeChar = L'x';
    bool ok = fd >= 0 && q > 0 && GetConsoleMode(h, &mode) &&
        SetConsoleMode(h, mode | ENABLE_LINE_INPUT) && FlushConsoleInputBuffer(h) &&
        bhop_poll_add(q, fd, 31) == 0 &&
        WriteConsoleInputW(h, &key, 1, &count) &&
        bhop_poll_fetch(q, &token, &err, 1) == 0;
    key.Event.KeyEvent.uChar.UnicodeChar = L'\r';
    ok = ok && WriteConsoleInputW(h, &key, 1, &count) &&
         bhop_poll_fetch(q, &token, &err, 1) == 1 && token == 31 && !err &&
         bhop_poll_fetch(q, &token, &err, 1) == 0;
    /* Readiness is an observation: the same characters are still queued.
     * Raw input only needs one character, with no trailing newline. */
    INPUT_RECORD first;
    ok = ok && PeekConsoleInputW(h, &first, 1, &count) && count == 1 &&
         first.EventType == KEY_EVENT && first.Event.KeyEvent.uChar.UnicodeChar == L'x' &&
         SetConsoleMode(h, mode & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT)) && FlushConsoleInputBuffer(h);
    key.Event.KeyEvent.uChar.UnicodeChar = L'z';
    ok = ok && bhop_poll_add(q, fd, 32) == 0 &&
         bhop_poll_fetch(q, &token, &err, 1) == 0 &&
         WriteConsoleInputW(h, &key, 1, &count) &&
         bhop_poll_fetch(q, &token, &err, 1) == 1 && token == 32 && !err;
    HANDLE screen = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (screen == INVALID_HANDLE_VALUE)
        ok = false;
    else {
        int out = _open_osfhandle((intptr_t)screen, _O_BINARY);
        ok = ok && out >= 0 && bhop_wait_fd(out, BHOP_FD_WRITE, 0) == 0;
        if (out >= 0) _close(out);
        else CloseHandle(screen);
    }
    if (q > 0) bhop_poll_close(q);
    if (fd >= 0) _close(fd);
    else CloseHandle(h);
    return ok;
}
