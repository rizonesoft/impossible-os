/* Index compatibility with Windows 11 build 26300. Only the positions
 * come from the reference system. All artwork comes from the OS icon store. */
#include "desktop/win32/win32_icons.h"

/* Multiple slots in the source libraries present the same stock image. */
static const win32_icon_map_entry_t shell32_icon_map[] = {
    {  0, ICON_FILE_DEFAULT },
    {  1, ICON_TEXT_FILE },
    {  2, ICON_EXE_DEFAULT },
    {  3, ICON_FOLDER_CLOSED },
    {  4, ICON_FOLDER_OPEN },
    { 15, ICON_DESKTOP_COMPUTER },
    { 22, ICON_SEARCH },
    { 23, ICON_QUESTION },
    { 27, ICON_POWER },
    { 28, ICON_SHARE },
    { 29, ICON_LINK },
    { 31, ICON_RECYCLE_BIN_EMPTY },
    { 32, ICON_RECYCLE_BIN_FULL },
    { 47, ICON_LOCK },
    { 62, ICON_RECYCLE_BIN_FULL },
    { 63, ICON_RECYCLE_BIN_FULL },
    { 64, ICON_RECYCLE_BIN_FULL },
    { 77, ICON_WARNING },
    {131, ICON_DELETE },
    {145, ICON_RECYCLE_BIN_EMPTY },
    {154, ICON_QUESTION },
    {209, ICON_SEARCH },
    {210, ICON_QUESTION },
    {221, ICON_INFO },
    {233, ICON_WARNING },
    {235, ICON_WARNING },
    {236, ICON_WARNING },
    {237, ICON_WARNING },
    {268, ICON_SEARCH },
    {277, ICON_INFO },
};

static const win32_icon_map_entry_t imageres_icon_map[] = {
    {  2, ICON_FILE_DEFAULT },
    {  3, ICON_FOLDER_CLOSED },
    {  4, ICON_FOLDER_OPEN },
    { 11, ICON_EXE_DEFAULT },
    { 49, ICON_RECYCLE_BIN_FULL },
    { 50, ICON_RECYCLE_BIN_EMPTY },
    { 76, ICON_INFO },
    { 79, ICON_WARNING },
    { 84, ICON_DELETE },
    { 85, ICON_TEXT_FILE },
    { 93, ICON_ERROR },
    { 94, ICON_QUESTION },
    {104, ICON_DESKTOP_COMPUTER },
    {154, ICON_LINK },
    {155, ICON_SHARE },
    {168, ICON_SEARCH },
};

system_icon_t win32_shell_icon_id(int dll, int index)
{
    const win32_icon_map_entry_t *map;
    size_t count;
    switch (dll) {
    case WIN32_DLL_SHELL32:
        map = shell32_icon_map;
        count = sizeof(shell32_icon_map) / sizeof(*map);
        break;
    case WIN32_DLL_IMAGERES:
        map = imageres_icon_map;
        count = sizeof(imageres_icon_map) / sizeof(*map);
        break;
    default:
        return ICON_EXE_DEFAULT;
    }
    for (size_t i = 0; i < count; ++i)
        if (map[i].index == index)
            return map[i].icon;
    return ICON_EXE_DEFAULT;
}

icon_bitmap_t *win32_shell_icon(int dll, int index)
{
    return icon_get(win32_shell_icon_id(dll, index), 16);
}

system_icon_t win32_idi_to_sysicon(uintptr_t idi)
{
    switch (idi) {
    case IDI_APPLICATION: return ICON_EXE_DEFAULT;
    case IDI_ERROR:       return ICON_ERROR;
    case IDI_QUESTION:    return ICON_QUESTION;
    case IDI_WARNING:     return ICON_WARNING;
    case IDI_INFORMATION: return ICON_INFO;
    default:              return ICON_EXE_DEFAULT;
    }
}
