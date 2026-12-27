/* Tests that the mode of HDR Output is read from the ini and saved by the toggle key. Run it with an empty folder. */
#include <windows.h>
#include <cstdio>
static bool test_key_down;
static SHORT test_key(int key) { return key == VK_F9 && test_key_down ? (SHORT)0x8000 : 0; }
#define GetAsyncKeyState test_key
#define GetForegroundWindow() GetAncestor(g_out.window, GA_ROOT)
#include "hdr.cpp"

static int failures;
static void check(const char *what, bool ok) { std::printf("%s: %s\n", ok ? "ok" : "FAILED", what); failures += !ok; }
static void press() { test_key_down = true; check_toggle_key(); test_key_down = false; check_toggle_key(); }
static int saved() { return (int)GetPrivateProfileIntA("HDR", "Mode", -1, g_ini); }

int main(int, char **argv) {
    std::snprintf(g_dir, sizeof g_dir, "%s\\", argv[1]);
    read_settings();
    check("without an ini the mode is real", g_settings.mode == MODE_SCENE);
    g_out.window = GetDesktopWindow();
    const int order[] = {MODE_STRETCH, MODE_OFF, MODE_SCENE};
    for (int mode : order) {
        press();
        check("the key changes the mode and saves it", g_settings.mode == mode && saved() == mode);
        g_settings.mode = -1;
        read_settings();
        check("  the next start has the same mode", g_settings.mode == mode);
    }
    WritePrivateProfileStringA("HDR", "Mode", "2", g_ini);
    AppRecipes_ReadSettings();
    check("a change from the menu is used", g_settings.mode == MODE_OFF);
    WritePrivateProfileStringA("HDR", "Mode", "7", g_ini);
    AppRecipes_ReadSettings();
    check("an unknown number becomes real", g_settings.mode == MODE_SCENE);
    std::printf("%d failed\n", failures);
    return failures;
}
