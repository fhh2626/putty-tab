/* Test-only entry wrapper: run the unmodified historical window.c with an
 * isolated HKCU. No product command-line modes or production timing changes. */
#define WinMain legacy_WinMain
#include "../windows/window.c"
#undef WinMain

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdline, int show)
{
    wchar_t keyname[128];
    _snwprintf(keyname, lenof(keyname), L"Software\\PuTTY-Reconfig-Test-%lu", GetCurrentProcessId());
    HKEY key = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, keyname, 0, NULL, REG_OPTION_VOLATILE,
                        KEY_ALL_ACCESS, NULL, &key, NULL) != ERROR_SUCCESS)
        return 90;
    if (RegOverridePredefKey(HKEY_CURRENT_USER, key) != ERROR_SUCCESS) {
        RegCloseKey(key);
        return 91;
    }
    /* The owning driver deletes this private tree after child exit, including
     * cleanup_exit paths, which intentionally do not return here. */
    return legacy_WinMain(inst, prev, cmdline, show);
}
