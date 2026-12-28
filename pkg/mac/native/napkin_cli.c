/* Tiny Windows console shim (`cli\napkin.com`) paired with the GUI-subsystem `Napkin Canvas.exe`.
 * Typing `napkin ...` in PowerShell or cmd runs this shim synchronously with normal console I/O
 * and exit codes, while double-clicking `Napkin Canvas.exe` opens the desktop app with no console flash. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>

static BOOL WINAPI ignore_ctrl(DWORD type) {
    return type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT;
}

static const WCHAR *skip_argv0(const WCHAR *cmd) {
    if (!cmd) return L"";
    while (*cmd == L' ' || *cmd == L'\t') cmd++;
    if (*cmd == L'"') {
        cmd++;
        while (*cmd && *cmd != L'"') cmd++;
        if (*cmd == L'"') cmd++;
    } else {
        while (*cmd && *cmd != L' ' && *cmd != L'\t') cmd++;
    }
    while (*cmd == L' ' || *cmd == L'\t') cmd++;
    return cmd;
}

static int try_target(WCHAR *buf, DWORD dir_len, const WCHAR *name) {
    DWORD i = 0;
    while (name[i]) {
        buf[dir_len + i] = name[i];
        i++;
    }
    buf[dir_len + i] = L'\0';
    return GetFileAttributesW(buf) != INVALID_FILE_ATTRIBUTES;
}

static int resolve_napkin_exe(WCHAR *out, DWORD cap) {
    DWORD path_len = GetModuleFileNameW(NULL, out, cap);
    if (path_len == 0 || path_len >= cap - 48) return 0;

    DWORD slash = path_len;
    while (slash > 0 && out[slash - 1] != L'\\' && out[slash - 1] != L'/') slash--;

    /* First check beside napkin.com (`.\Napkin Canvas.exe` or `.\napkin.exe`). */
    if (try_target(out, slash, L"Napkin Canvas.exe")) return 1;
    if (try_target(out, slash, L"napkin.exe")) return 1;

    /* Then check one level up (`..\Napkin Canvas.exe` or `..\napkin.exe`), for `cli\napkin.com`. */
    if (slash > 1) {
        DWORD up = slash - 1;
        while (up > 0 && out[up - 1] != L'\\' && out[up - 1] != L'/') up--;
        if (try_target(out, up, L"Napkin Canvas.exe")) return 1;
        if (try_target(out, up, L"napkin.exe")) return 1;
    }
    return 0;
}

int main(void) {
    WCHAR exe_path[32768];
    if (!resolve_napkin_exe(exe_path, (DWORD)(sizeof(exe_path) / sizeof(exe_path[0])))) return 1;

    const WCHAR *tail = skip_argv0(GetCommandLineW());
    size_t exe_len = lstrlenW(exe_path);
    size_t tail_len = lstrlenW(tail);
    size_t buf_len = exe_len + tail_len + 8;
    WCHAR *cmdline = (WCHAR *)malloc(buf_len * sizeof(WCHAR));
    if (!cmdline) return 1;

    WCHAR *p = cmdline;
    *p++ = L'"';
    CopyMemory(p, exe_path, exe_len * sizeof(WCHAR));
    p += exe_len;
    *p++ = L'"';
    if (tail_len > 0) {
        *p++ = L' ';
        CopyMemory(p, tail, tail_len * sizeof(WCHAR));
        p += tail_len;
    }
    *p = L'\0';

    /* If someone double-clicks napkin.com directly with no arguments, launch the GUI detached. */
    DWORD pids[4];
    DWORD out_type = GetFileType(GetStdHandle(STD_OUTPUT_HANDLE));
    int redirected = (out_type == FILE_TYPE_PIPE || out_type == FILE_TYPE_DISK);
    int standalone = (!redirected && tail_len == 0 && GetConsoleProcessList(pids, 4) == 1);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);
    if (!standalone) {
        SetEnvironmentVariableW(L"NAPKIN_CLI", L"1");
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError  = GetStdHandle(STD_ERROR_HANDLE);
    }

    DWORD flags = standalone ? DETACHED_PROCESS : 0;
    BOOL inherit = standalone ? FALSE : TRUE;
    if (!CreateProcessW(exe_path, cmdline, NULL, NULL, inherit, flags, NULL, NULL, &si, &pi)) {
        free(cmdline);
        return 1;
    }
    free(cmdline);

    if (standalone) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return 0;
    }

    SetConsoleCtrlHandler(ignore_ctrl, TRUE);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}
