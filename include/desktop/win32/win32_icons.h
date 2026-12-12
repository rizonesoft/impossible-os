/* Win32 shell image indices and stock integer icon resources. */
#pragma once

#include "icon_store.h"

#define WIN32_DLL_SHELL32  1
#define WIN32_DLL_IMAGERES 2

#define IDI_APPLICATION 32512
#define IDI_ERROR       32513
#define IDI_QUESTION    32514
#define IDI_WARNING     32515
#define IDI_INFORMATION 32516

typedef struct {
    int index;
    system_icon_t icon;
} win32_icon_map_entry_t;

/* Both ID lookups default to ICON_EXE_DEFAULT. DLL indices are zero-based.
 * A negative resource number or a named resource pointer is unsupported. */
system_icon_t win32_shell_icon_id(int dll, int index);
system_icon_t win32_idi_to_sysicon(uintptr_t idi);

/* Desktop thread only. Serialize the entire lookup and draw against other
 * icon store activity, including cache eviction and theme changes.
 * Borrow the 16 px cache entry for immediate drawing. May return NULL when
 * the store or asset is unavailable. Never free or retain across eviction. */
icon_bitmap_t *win32_shell_icon(int dll, int index);
