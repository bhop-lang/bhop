#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

int bhop_on_thread(const unsigned char *cfg, int x);

struct ft_args {
    const unsigned char *cfg;
    int x;
    int result;
};

#ifdef _WIN32
static unsigned __stdcall ft_thread_main(void *p)
#else
static void *ft_thread_main(void *p)
#endif
{
    struct ft_args *a = (struct ft_args *)p;
    a->result = bhop_on_thread(a->cfg, a->x);
    return 0;
}

int c_call_on_new_thread(const unsigned char *cfg, int x) {
    struct ft_args a = { cfg, x };
#ifdef _WIN32
    HANDLE t = (HANDLE)_beginthreadex(NULL, 0, ft_thread_main, &a, 0, NULL);
    if (!t) return -1;
    DWORD waited = WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    if (waited != WAIT_OBJECT_0) return -2;
#else
    pthread_t t;
    if (pthread_create(&t, 0, ft_thread_main, &a) != 0) {
        return -1;
    }
    if (pthread_join(t, 0) != 0) {
        return -2;
    }
#endif
    return a.result;
}
