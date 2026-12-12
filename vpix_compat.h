/* DEVIL MASTER'S NOTE:
   This file was generated from scratch by a clanker to create a Raspberry Pi port.
   If that goes against your beliefs in any way, feel free to do the open source thing and fork it. =:^) */

/* vpix_compat.h - minimal Windows API shims so the MallVR sources compile on Linux (SDL2).
   Include this INSTEAD of <windows.h> in the non-Windows branch of each vpix_* file:

       #ifdef _WIN32
       #include <windows.h>
       #else
       #include "vpix_compat.h"
       #endif

   GetAsyncKeyState() is answered from SDL's keyboard/mouse state, which DOSBox-X's main thread already keeps
   up to date by pumping SDL events. Reading it from another thread is technically a data race, but it is only
   a snapshot of key flags and is fine in practice. */
#ifndef VPIX_COMPAT_H
#define VPIX_COMPAT_H
#ifndef _WIN32

#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <limits.h>
#include <sys/stat.h>
#include <dirent.h>
#include <chrono>
#include <thread>
#include <SDL.h>

typedef uint32_t DWORD;
typedef unsigned long long ULONGLONG;
#ifndef MAX_PATH
#define MAX_PATH PATH_MAX
#endif

#define _stricmp  strcasecmp
#define _strnicmp strncasecmp
static inline int _mkdir(const char *p) { return mkdir(p, 0755); }

static inline ULONGLONG GetTickCount64() {
    using namespace std::chrono;
    return (ULONGLONG)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
static inline void Sleep(unsigned ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
#define ExitProcess(code) _exit(code)


/* QueryPerformanceCounter / Frequency (nanosecond ticks) */
union LARGE_INTEGER { long long QuadPart; };
static inline int QueryPerformanceFrequency(LARGE_INTEGER *f) { f->QuadPart = 1000000000LL; return 1; }
static inline int QueryPerformanceCounter(LARGE_INTEGER *c) {
    c->QuadPart = (long long)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    return 1;
}

/* ---- host file names: the game's data is named in upper case with backslashes (Windows is case-blind, Linux is not) ---- */
#include <stdio.h>
#include <string>
/* the real path of p: backslashes become '/', and every path component is looked up in its folder ignoring letter case.
   A part that does not exist is left as written, so fopen(..., "w") still creates new files. */
static inline std::string vpix_resolve(const std::string &in) {
    std::string p = in;
    for (size_t i = 0; i < p.size(); i++) if (p[i] == '\\') p[i] = '/';
    struct stat st;
    if (stat(p.c_str(), &st) == 0) return p;
    const bool abs = !p.empty() && p[0] == '/';
    std::string cur = abs ? "/" : "";
    size_t i = 0; bool lost = false;
    while (i <= p.size()) {
        size_t j = p.find('/', i);
        if (j == std::string::npos) j = p.size();
        const std::string comp = p.substr(i, j - i);
        i = j + 1;
        if (comp.empty() || comp == ".") continue;
        std::string cand = cur.empty() ? comp : (cur == "/" ? "/" + comp : cur + "/" + comp);
        if (!lost && stat(cand.c_str(), &st) != 0) {
            bool found = false;
            if (DIR *d = opendir(cur.empty() ? "." : cur.c_str())) {
                while (struct dirent *e = readdir(d)) if (!strcasecmp(e->d_name, comp.c_str())) { cand = cur.empty() ? std::string(e->d_name) : (cur == "/" ? "/" + std::string(e->d_name) : cur + "/" + e->d_name); found = true; break; }
                closedir(d);
            }
            if (!found) lost = true;
        }
        cur = cand;
    }
    return cur.empty() ? p : cur;
}
static inline FILE *vpix_fopen(const char *path, const char *mode) { return fopen(vpix_resolve(path).c_str(), mode); }
/* a shell command line for ffmpeg: backslashes to '/', and the quoted input file after -i resolved the same way */
static inline std::string vpix_fix_cmd(const char *cmd) {
    std::string c = cmd;
    for (size_t i = 0; i < c.size(); i++) if (c[i] == '\\') c[i] = '/';
    size_t a = c.find("-i \"");
    if (a != std::string::npos) {
        a += 4; size_t b = c.find('"', a);
        if (b != std::string::npos) c = c.substr(0, a) + vpix_resolve(c.substr(a, b - a)) + c.substr(b);
    }
    return c;
}

/* Virtual-key codes used by the sources (values are the Windows ones, so 'A'..'Z' and '0'..'9' are plain ASCII). */
enum {
    VK_LBUTTON = 0x01, VK_RBUTTON = 0x02, VK_MBUTTON = 0x04, VK_BACK = 0x08, VK_TAB = 0x09, VK_SHIFT = 0x10,
    VK_CONTROL = 0x11, VK_MENU = 0x12, VK_SCROLL = 0x91, VK_ESCAPE = 0x1B, VK_SPACE = 0x20, VK_PRIOR = 0x21,
    VK_NEXT = 0x22, VK_HOME = 0x24, VK_LEFT = 0x25, VK_UP = 0x26, VK_RIGHT = 0x27, VK_DOWN = 0x28,
    VK_F1 = 0x70, VK_F2, VK_F3, VK_F4, VK_F5, VK_F6, VK_F7, VK_F8, VK_F9, VK_F10, VK_F11, VK_F12,
    VK_OEM_4 = 0xDB /* [ */, VK_OEM_6 = 0xDD /* ] */
};

/* Returns 0x8000 when the key/button is down, like the Windows call. */
static inline short GetAsyncKeyState(int vk) {
    int n = 0;
    const Uint8 *k = SDL_GetKeyboardState(&n);
    auto key = [&](SDL_Scancode s) { return k && (int)s < n && k[s]; };
    bool down = false;
    if (vk >= 'A' && vk <= 'Z')      down = key((SDL_Scancode)(SDL_SCANCODE_A + (vk - 'A')));
    else if (vk >= '1' && vk <= '9') down = key((SDL_Scancode)(SDL_SCANCODE_1 + (vk - '1')));
    else if (vk == '0')              down = key(SDL_SCANCODE_0);
    else if (vk >= VK_F1 && vk <= VK_F12) down = key((SDL_Scancode)(SDL_SCANCODE_F1 + (vk - VK_F1)));
    else switch (vk) {
        case VK_LBUTTON: case VK_RBUTTON: case VK_MBUTTON: {
            Uint32 b = SDL_GetMouseState(NULL, NULL);
            down = (b & SDL_BUTTON(vk == VK_LBUTTON ? SDL_BUTTON_LEFT : vk == VK_RBUTTON ? SDL_BUTTON_RIGHT : SDL_BUTTON_MIDDLE)) != 0;
            break; }
        case VK_BACK:    down = key(SDL_SCANCODE_BACKSPACE); break;
        case VK_TAB:     down = key(SDL_SCANCODE_TAB); break;
        case VK_SHIFT:   down = key(SDL_SCANCODE_LSHIFT) || key(SDL_SCANCODE_RSHIFT); break;
        case VK_CONTROL: down = key(SDL_SCANCODE_LCTRL)  || key(SDL_SCANCODE_RCTRL); break;
        case VK_MENU:    down = key(SDL_SCANCODE_LALT)   || key(SDL_SCANCODE_RALT); break;
        case VK_SCROLL:  down = key(SDL_SCANCODE_SCROLLLOCK); break;
        case VK_ESCAPE:  down = key(SDL_SCANCODE_ESCAPE); break;
        case VK_SPACE:   down = key(SDL_SCANCODE_SPACE); break;
        case VK_PRIOR:   down = key(SDL_SCANCODE_PAGEUP); break;
        case VK_NEXT:    down = key(SDL_SCANCODE_PAGEDOWN); break;
        case VK_HOME:    down = key(SDL_SCANCODE_HOME); break;
        case VK_LEFT:    down = key(SDL_SCANCODE_LEFT); break;
        case VK_UP:      down = key(SDL_SCANCODE_UP); break;
        case VK_RIGHT:   down = key(SDL_SCANCODE_RIGHT); break;
        case VK_DOWN:    down = key(SDL_SCANCODE_DOWN); break;
        case VK_OEM_4:   down = key(SDL_SCANCODE_LEFTBRACKET); break;
        case VK_OEM_6:   down = key(SDL_SCANCODE_RIGHTBRACKET); break;
    }
    return down ? (short)0x8000 : 0;
}


/* ---- Winsock -> POSIX sockets (for vpix_net.cpp) ---- */
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <fcntl.h>
#include <errno.h>
typedef int SOCKET;
#define INVALID_SOCKET (-1)
#define SOCKET_ERROR   (-1)
#define closesocket(s) close(s)
#ifndef FIONBIO
#define FIONBIO 0x5421
#endif
struct WSADATA { int unused; };
#define MAKEWORD(a, b) ((uint16_t)(((uint8_t)(a)) | ((uint16_t)((uint8_t)(b))) << 8))
static inline int WSAStartup(uint16_t, WSADATA *) { return 0; }
static inline int WSAGetLastError() { return errno; }
/* ioctlsocket(s, FIONBIO, &flag): only the non-blocking toggle is used */
static inline int ioctlsocket(SOCKET s, long, unsigned long *arg) {
    int fl = fcntl(s, F_GETFL, 0);
    if (fl < 0) return -1;
    return fcntl(s, F_SETFL, (arg && *arg) ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
}

#endif /* !_WIN32 */
#endif /* VPIX_COMPAT_H */
