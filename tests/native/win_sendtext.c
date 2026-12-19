/* Post text + Enter to the command line edit of a visible top-level window whose
 * title contains argv[1]. Used by integration tests to type into an application's
 * command line without touching the keyboard. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static HWND g_edit;
static char g_title[256];

static BOOL CALLBACK child_proc(HWND hwnd, LPARAM lp)
{
    char cls[64];
    (void)lp;
    GetClassNameA(hwnd, cls, sizeof(cls));
    if (!strncmp(cls, "RichEdit", 8) && IsWindowVisible(hwnd)) g_edit = hwnd;
    return g_edit ? FALSE : TRUE;
}

static BOOL CALLBACK top_proc(HWND hwnd, LPARAM lp)
{
    char title[256];
    (void)lp;
    if (!IsWindowVisible(hwnd)) return TRUE;
    if (!GetWindowTextA(hwnd, title, sizeof(title))) return TRUE;
    if (!strstr(title, g_title)) return TRUE;
    EnumChildWindows(hwnd, child_proc, 0);
    return g_edit ? FALSE : TRUE;
}

int main(int argc, char **argv)
{
    const char *p;
    if (argc < 3) { fprintf(stderr, "usage: win_sendtext.exe TITLE TEXT\n"); return 2; }
    snprintf(g_title, sizeof(g_title), "%s", argv[1]);
    EnumWindows(top_proc, 0);
    if (!g_edit)
    {
        fprintf(stderr, "no RichEdit command line for title containing '%s'\n", g_title);
        return 1;
    }
    printf("edit %p\n", (void *)g_edit);
    for (p = argv[2]; *p; p++)
    {
        PostMessageW(g_edit, WM_CHAR, (unsigned char)*p, 1);
        Sleep(20);
    }
    PostMessageW(g_edit, WM_KEYDOWN, VK_RETURN, 1);
    PostMessageW(g_edit, WM_CHAR, '\r', 1);
    PostMessageW(g_edit, WM_KEYUP, VK_RETURN, 0xc0000001);
    return 0;
}
