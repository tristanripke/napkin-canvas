#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <stdint.h>
#include <stdlib.h>
#include <windows.h>

struct nk_win_bell {
    HANDLE change;
    HANDLE stop;
    HANDLE thread;
    SOCKET sock_read;
    SOCKET sock_write;
};

static DWORD WINAPI bell_thread(LPVOID arg) {
    struct nk_win_bell *b = (struct nk_win_bell *)arg;
    HANDLE handles[2] = { b->stop, b->change };
    for (;;) {
        DWORD wait = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (wait == WAIT_OBJECT_0 + 1) {
            if (!FindNextChangeNotification(b->change)) break;
            // Coalesce burst notifications already queued by the OS.
            while (WaitForSingleObject(b->change, 0) == WAIT_OBJECT_0) {
                if (!FindNextChangeNotification(b->change)) goto done;
            }
            const char one = 1;
            send(b->sock_write, &one, 1, 0);
        } else {
            break;
        }
    }
done:
    return 0;
}

uint64_t nk_win_bell_open(const uint8_t *path, size_t len, uint64_t read_sock, uint64_t write_sock) {
    if (!path || len == 0 || len > 32767) return 0;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)path, (int)len, NULL, 0);
    if (wlen <= 0) return 0;
    WCHAR *wpath = (WCHAR *)malloc((size_t)(wlen + 1) * sizeof(WCHAR));
    if (!wpath) return 0;
    MultiByteToWideChar(CP_UTF8, 0, (const char *)path, (int)len, wpath, wlen);
    wpath[wlen] = 0;
    for (int i = 0; i < wlen; i++) {
        if (wpath[i] == L'/') wpath[i] = L'\\';
    }

    DWORD filter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME
        | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE;
    HANDLE change = FindFirstChangeNotificationW(wpath, TRUE, filter);
    free(wpath);
    if (change == INVALID_HANDLE_VALUE) return 0;

    HANDLE stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!stop) {
        FindCloseChangeNotification(change);
        return 0;
    }

    struct nk_win_bell *b = (struct nk_win_bell *)calloc(1, sizeof(*b));
    if (!b) {
        CloseHandle(stop);
        FindCloseChangeNotification(change);
        return 0;
    }
    b->change = change;
    b->stop = stop;
    b->sock_read = (SOCKET)(uintptr_t)read_sock;
    b->sock_write = (SOCKET)(uintptr_t)write_sock;

    int nodelay = 1;
    setsockopt(b->sock_write, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, sizeof(nodelay));

    b->thread = CreateThread(NULL, 0, bell_thread, b, 0, NULL);
    if (!b->thread) {
        CloseHandle(stop);
        FindCloseChangeNotification(change);
        free(b);
        return 0;
    }
    return (uint64_t)(uintptr_t)b;
}

void nk_win_bell_quiet(uint64_t raw) {
    if (!raw) return;
    struct nk_win_bell *b = (struct nk_win_bell *)(uintptr_t)raw;
    char buf[4096];
    while (recv(b->sock_read, buf, (int)sizeof(buf), 0) > 0) {}
}

void nk_win_bell_close(uint64_t raw) {
    if (!raw) return;
    struct nk_win_bell *b = (struct nk_win_bell *)(uintptr_t)raw;
    SetEvent(b->stop);
    WaitForSingleObject(b->thread, INFINITE);
    CloseHandle(b->thread);
    CloseHandle(b->stop);
    FindCloseChangeNotification(b->change);
    free(b);
}
#endif
