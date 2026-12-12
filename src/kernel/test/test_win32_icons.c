/* Shell DLL ordinals and USER32 integer resources are separate namespaces. */
#include "kernel/test/test.h"
#include "kernel/test/icon_store_test.h"
#include "desktop/win32/win32_icons.h"

static void test_shell_ordinals(void)
{
    TEST_ASSERT(win32_shell_icon_id(WIN32_DLL_SHELL32, 0) == ICON_FILE_DEFAULT,
                "shell32 starts with the unassociated document");
    TEST_ASSERT(win32_shell_icon_id(WIN32_DLL_SHELL32, 2) == ICON_EXE_DEFAULT &&
                win32_shell_icon_id(WIN32_DLL_IMAGERES, 2) == ICON_FILE_DEFAULT,
                "same ordinal has distinct DLL meanings");
    TEST_ASSERT(win32_shell_icon_id(WIN32_DLL_SHELL32, 3) == ICON_FOLDER_CLOSED &&
                win32_shell_icon_id(WIN32_DLL_SHELL32, 4) == ICON_FOLDER_OPEN,
                "closed and open folder order");
    TEST_ASSERT(win32_shell_icon_id(WIN32_DLL_SHELL32, 28) == ICON_SHARE &&
                win32_shell_icon_id(WIN32_DLL_SHELL32, 29) == ICON_LINK,
                "overlays are share and link");
    TEST_ASSERT(win32_shell_icon_id(WIN32_DLL_SHELL32, 31) == ICON_RECYCLE_BIN_EMPTY &&
                win32_shell_icon_id(WIN32_DLL_SHELL32, 32) == ICON_RECYCLE_BIN_FULL,
                "shell32 empty and full bin");
    TEST_ASSERT(win32_shell_icon_id(WIN32_DLL_IMAGERES, 49) == ICON_RECYCLE_BIN_FULL &&
                win32_shell_icon_id(WIN32_DLL_IMAGERES, 50) == ICON_RECYCLE_BIN_EMPTY &&
                win32_shell_icon_id(WIN32_DLL_IMAGERES, 104) == ICON_DESKTOP_COMPUTER,
                "imageres bin order and computer");
    TEST_ASSERT(win32_shell_icon_id(WIN32_DLL_SHELL32, 277) == ICON_INFO &&
                win32_shell_icon_id(WIN32_DLL_IMAGERES, 168) == ICON_SEARCH,
                "late entries retain full index");
    TEST_ASSERT(win32_shell_icon_id(0, 3) == ICON_EXE_DEFAULT &&
                win32_shell_icon_id(WIN32_DLL_SHELL32, -3) == ICON_EXE_DEFAULT &&
                win32_shell_icon_id(WIN32_DLL_IMAGERES, 65539) == ICON_EXE_DEFAULT,
                "unknown DLL, negative and large indices use the executable icon");
}

static void test_stock_resources(void)
{
    TEST_ASSERT(win32_idi_to_sysicon(32512) == ICON_EXE_DEFAULT &&
                win32_idi_to_sysicon(32513) == ICON_ERROR &&
                win32_idi_to_sysicon(32514) == ICON_QUESTION &&
                win32_idi_to_sysicon(32515) == ICON_WARNING &&
                win32_idi_to_sysicon(32516) == ICON_INFO, "standard stock resource IDs");
    TEST_ASSERT(win32_idi_to_sysicon(3) == ICON_EXE_DEFAULT &&
                win32_idi_to_sysicon(0x100000000ULL + 32513) == ICON_EXE_DEFAULT,
                "a shell ordinal or pointer with matching low bits is not an IDI");
}

static void test_shell_bitmaps(void)
{
    /* Distinct borrowed images let the test observe the entire lookup,
     * including the DLL, ordinal, requested size and fallback, in one call. */
    enum { APP, FILE_ICON, OPEN, EMPTY, FULL, IMAGES };
    static const system_icon_t ids[IMAGES] = {
        ICON_EXE_DEFAULT, ICON_FILE_DEFAULT, ICON_FOLDER_OPEN,
        ICON_RECYCLE_BIN_EMPTY, ICON_RECYCLE_BIN_FULL
    };
    static uint32_t pixels[IMAGES][16 * 16];
    static const struct { int dll, index, image; } cases[] = {
        {WIN32_DLL_SHELL32, 2, APP},
        {WIN32_DLL_IMAGERES, 2, FILE_ICON},
        {WIN32_DLL_SHELL32, 4, OPEN},
        {WIN32_DLL_IMAGERES, 4, OPEN},
        {WIN32_DLL_SHELL32, 31, EMPTY},
        {WIN32_DLL_SHELL32, 32, FULL},
        {WIN32_DLL_IMAGERES, 49, FULL},
        {WIN32_DLL_IMAGERES, 50, EMPTY},
        {WIN32_DLL_IMAGERES, -1, APP},
        {0, 4, APP},
    };
    int ready = icon_store_test_force_ready(0);
    int ok = 1;
    for (int i = 0; i < IMAGES; ++i) {
        pixels[i][0] = 0xff123400u + (uint32_t)i;
        if (icon_cache_insert_borrowed_for_test(ids[i], 16, pixels[i], 16, 16) != 0)
            ok = 0;
    }
    TEST_ASSERT(ok, "all distinct native bitmaps inserted");
    TEST_ASSERT(!win32_shell_icon(WIN32_DLL_SHELL32, 4), "unready store hides even a cached icon");
    icon_store_test_force_ready(1);
    /* The unit-test boot has no IRES pack. Closed folder was not injected. */
    TEST_ASSERT(!win32_shell_icon(WIN32_DLL_SHELL32, 3), "missing asset stays unavailable");
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        icon_bitmap_t *hit = win32_shell_icon(cases[i].dll, cases[i].index);
        TEST_ASSERT(hit && hit->pixels == pixels[cases[i].image] && hit->pixels[0] &&
                    hit->width == 16 && hit->height == 16, "DLL and index select the expected 16 px image");
    }
    icon_cache_reset_for_test();
    icon_store_test_force_ready(ready);
}

void test_register_win32_icons(void)
{
    test_suite_register_cat("Win32 shell DLL indices", test_shell_ordinals, TEST_CAT_DESKTOP);
    test_suite_register_cat("Win32 IDI resources", test_stock_resources, TEST_CAT_DESKTOP);
    test_suite_register_cat("Win32 cached shell icons", test_shell_bitmaps, TEST_CAT_DESKTOP);
}
