#include <stdio.h>
#include <wchar.h>
#include <windows.h>
int wmain(int argc, wchar_t **argv)
{
    if (argc == 2 && !wcscmp(argv[1], L"high")) ExitProcess(0xffffffffu);
    if (argc == 2 && !wcscmp(argv[1], L"259")) return 259;
    if (argc == 2 && !wcscmp(argv[1], L"echo")) {
        int c = getchar();
        if (c == EOF || getchar() != EOF) return 6;
        putchar(c);
        return 0;
    }
    if (argc == 2 && !wcscmp(argv[1], L"input"))
        return getchar() == 'K' && getchar() == EOF ? 0 : 6;
    if (argc == 2 && !wcscmp(argv[1], L"bulk")) {
        char data[4096] = {0};
        for (int i = 0; i < 32; i++) {
            fwrite(data, 1, sizeof data, stdout);
            fwrite(data, 1, sizeof data, stderr);
        }
        return 0;
    }
    if (argc == 2 && !wcscmp(argv[1], L"sleep")) {
        Sleep(INFINITE);
        return 2;
    }
    wchar_t cwd[1024], value[64];
    if (argc != 5 || wcscmp(argv[1], L"") || wcscmp(argv[2], L"space \"quote\" \\") ||
        wcscmp(argv[3], L"\u03bb") || !GetCurrentDirectoryW(1024, cwd) || _wcsicmp(cwd, argv[4]) ||
        !GetEnvironmentVariableW(L"BHOP_CHILD_VALUE", value, 64) || wcscmp(value, L"\u03bb"))
        return 8;
    if (getchar() != EOF) return 9;
    fputs("output", stdout);
    fputs("error", stderr);
    return 7;
}
