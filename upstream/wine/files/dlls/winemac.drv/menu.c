/*
 * MACDRV Windows menus in the Mac menu bar
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"
#include "macdrv.h"

WINE_DEFAULT_DEBUG_CHANNEL(macdrv);

/* A menu bar copied into the Mac menu bar is bounded: an app that builds a menu of every file in a folder doesn't
 * get a menu bar of thousands of items (a submenu past the bound is filled when it opens) */
#define MENU_MAX_ITEMS  1500
#define MENU_MAX_DEPTH  8
#define MENU_MAX_TITLE  512

/* Mac function-key characters (NSEvent.h) */
#define MAC_KEY_UP          0xF700
#define MAC_KEY_DOWN        0xF701
#define MAC_KEY_LEFT        0xF702
#define MAC_KEY_RIGHT       0xF703
#define MAC_KEY_F1          0xF704
#define MAC_KEY_INSERT      0xF727
#define MAC_KEY_DELETE      0xF728
#define MAC_KEY_HOME        0xF729
#define MAC_KEY_END         0xF72B
#define MAC_KEY_PAGE_UP     0xF72C
#define MAC_KEY_PAGE_DOWN   0xF72D


static BOOL name_is(const WCHAR *str, UINT len, const char *name)
{
    UINT i;

    for (i = 0; i < len; i++)
    {
        WCHAR c = str[i];
        if (!name[i]) return FALSE;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c != (unsigned char)name[i]) return FALSE;
    }
    return !name[len];
}


/***********************************************************************
 *              parse_accelerator
 *
 * The key equivalent the Mac menu shows for a menu item's accelerator text ("Ctrl+Shift+S", "F3", "Del"). It's only
 * shown: the Mac menu never takes the key, the program's own accelerator table still handles it. Text this doesn't
 * know (another language's key names, "Num +") shows nothing.
 */
static void parse_accelerator(const WCHAR *text, UINT len, UniChar *key, unsigned int *modifiers)
{
    unsigned int mods = 0;

    *key = 0;
    *modifiers = 0;

    while (len && (*text == ' ' || *text == '\t')) { text++; len--; }
    while (len && (text[len - 1] == ' ' || text[len - 1] == '\t')) len--;

    while (len)
    {
        UINT n = 0;

        /* a part ends at '+', except a key that is '+' itself ("Ctrl++") */
        while (n < len && (text[n] != '+' || n == 0)) n++;

        if (n < len)  /* a modifier */
        {
            if (name_is(text, n, "ctrl") || name_is(text, n, "control") || name_is(text, n, "strg"))
                mods |= MACDRV_MENU_KEY_CONTROL;
            else if (name_is(text, n, "shift") || name_is(text, n, "umschalt"))
                mods |= MACDRV_MENU_KEY_SHIFT;
            else if (name_is(text, n, "alt"))
                mods |= MACDRV_MENU_KEY_OPTION;
            else
                return;
            text += n + 1;
            len -= n + 1;
            continue;
        }

        /* the key */
        if (n == 1)
        {
            WCHAR c = text[0];
            if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            if (c < 0x20 || c == 0x7f) return;
            *key = c;
        }
        else if ((text[0] == 'F' || text[0] == 'f') && n <= 3 && text[1] >= '1' && text[1] <= '9')
        {
            int number = text[1] - '0';
            if (n == 3)
            {
                if (text[2] < '0' || text[2] > '9') return;
                number = number * 10 + text[2] - '0';
            }
            if (number < 1 || number > 24) return;
            *key = MAC_KEY_F1 + number - 1;
        }
        else if (name_is(text, n, "del") || name_is(text, n, "delete")) *key = MAC_KEY_DELETE;
        else if (name_is(text, n, "ins") || name_is(text, n, "insert")) *key = MAC_KEY_INSERT;
        else if (name_is(text, n, "home")) *key = MAC_KEY_HOME;
        else if (name_is(text, n, "end")) *key = MAC_KEY_END;
        else if (name_is(text, n, "pgup") || name_is(text, n, "pageup") || name_is(text, n, "page up")) *key = MAC_KEY_PAGE_UP;
        else if (name_is(text, n, "pgdn") || name_is(text, n, "pagedown") || name_is(text, n, "page down")) *key = MAC_KEY_PAGE_DOWN;
        else if (name_is(text, n, "up")) *key = MAC_KEY_UP;
        else if (name_is(text, n, "down")) *key = MAC_KEY_DOWN;
        else if (name_is(text, n, "left")) *key = MAC_KEY_LEFT;
        else if (name_is(text, n, "right")) *key = MAC_KEY_RIGHT;
        else if (name_is(text, n, "esc") || name_is(text, n, "escape")) *key = 0x1b;
        else if (name_is(text, n, "enter") || name_is(text, n, "return")) *key = '\r';
        else if (name_is(text, n, "tab")) *key = '\t';
        else if (name_is(text, n, "space")) *key = ' ';
        else if (name_is(text, n, "backspace") || name_is(text, n, "bksp")) *key = 0x08;
        else return;

        *modifiers = mods;
        return;
    }
}


/***********************************************************************
 *              menu_title
 *
 * A menu item's title as the Mac shows it: mnemonics taken out ("&File" is "File", "&&" is "&", "ファイル(&F)" is
 * "ファイル") and the accelerator text after a tab split off.
 */
static CFStringRef menu_title(const WCHAR *text, UINT len, UniChar *key, unsigned int *modifiers)
{
    WCHAR plain[MENU_MAX_TITLE], buffer[MENU_MAX_TITLE];
    UINT i, n = 0, m = 0, title_len = len;

    for (i = 0; i < len; i++)
    {
        if (text[i] == '\t' || text[i] == '\b' || text[i] == '\a')
        {
            title_len = i;
            break;
        }
    }
    if (title_len > ARRAY_SIZE(plain)) title_len = ARRAY_SIZE(plain);

    /* "Name(&N)" titles (East Asian programs): the parenthesised mnemonic goes, with the spaces before it */
    for (i = 0; i < title_len; i++)
    {
        if (i + 3 < title_len && text[i] == '(' && text[i + 1] == '&' && text[i + 2] != '&' && text[i + 3] == ')')
        {
            while (n && plain[n - 1] == ' ') n--;
            i += 3;
            continue;
        }
        plain[n++] = text[i];
    }

    /* "&File" is "File", "&&" is "&" */
    for (i = 0; i < n; i++)
    {
        if (plain[i] == '&')
        {
            if (++i >= n) break;
        }
        buffer[m++] = plain[i];
    }

    while (m && (buffer[m - 1] == ' ' || buffer[m - 1] == '\t')) m--;
    if (title_len < len) parse_accelerator(text + title_len + 1, len - title_len - 1, key, modifiers);
    else *key = *modifiers = 0;
    if (!m) return NULL;
    return CFStringCreateWithCharacters(NULL, (const UniChar *)buffer, m);
}


static inline UINT64 hash_add(UINT64 hash, UINT64 value)
{
    int i;

    for (i = 0; i < 8; i++)
    {
        hash ^= (value >> (i * 8)) & 0xff;
        hash *= 0x100000001b3ull;
    }
    return hash;
}

static UINT64 hash_title(UINT64 hash, CFStringRef title)
{
    UniChar chars[64];
    CFIndex len, i, n;

    if (!title) return hash_add(hash, 0);
    len = CFStringGetLength(title);
    hash = hash_add(hash, len);
    for (i = 0; i < len; i += n)
    {
        CFIndex j;
        n = min(len - i, ARRAY_SIZE(chars));
        CFStringGetCharacters(title, CFRangeMake(i, n), chars);
        for (j = 0; j < n; j++) hash = hash_add(hash, chars[j]);
    }
    return hash;
}

/* A hash of everything the Mac menu shows of the menu: whether it changed since it was last given to the Mac */
static UINT64 hash_menu(UINT64 hash, const struct macdrv_menu *menu)
{
    int i;

    hash = hash_add(hash, (UINT_PTR)menu->handle);
    hash = hash_add(hash, menu->count | (menu->notify_by_pos << 30) | ((UINT64)menu->filled << 31));
    for (i = 0; i < menu->count; i++)
    {
        const struct macdrv_menu_item *item = &menu->items[i];
        hash = hash_add(hash, item->id);
        hash = hash_add(hash, item->pos | ((UINT64)item->flags << 32));
        hash = hash_add(hash, item->key | ((UINT64)item->key_modifiers << 32));
        hash = hash_title(hash, item->title);
        if (item->submenu) hash = hash_menu(hash, item->submenu);
        else hash = hash_add(hash, 0);
    }
    return hash;
}


/***********************************************************************
 *              build_menu
 *
 * Copy a Windows menu for the Mac menu, submenus down to depth (an unfilled submenu fills when it opens) and at most
 * *budget items in all.
 */
static struct macdrv_menu *build_menu(HMENU handle, int depth, int *budget, BOOL sysmenu)
{
    struct macdrv_menu *menu;
    MENUINFO info = { .cbSize = sizeof(info), .fMask = MIM_STYLE };
    INT count = (INT)NtUserGetMenuItemCount(handle);
    INT pos;

    if (count < 0) return NULL;
    if (!(menu = calloc(1, sizeof(*menu)))) return NULL;
    menu->handle = handle;
    if (NtUserGetMenuInfo(handle, &info) && (info.dwStyle & MNS_NOTIFYBYPOS)) menu->notify_by_pos = 1;
    if (depth < 0 || *budget <= 0) return menu;

    menu->filled = 1;
    if (!count) return menu;
    if (!(menu->items = calloc(count, sizeof(*menu->items)))) return menu;

    for (pos = 0; pos < count; pos++)
    {
        struct macdrv_menu_item *item = &menu->items[menu->count];
        WCHAR text[MENU_MAX_TITLE];
        MENUITEMINFOW mii = { .cbSize = sizeof(mii) };

        if (*budget <= 0)
        {
            /* the rest comes when the menu opens */
            menu->filled = 0;
            break;
        }

        mii.fMask = MIIM_FTYPE | MIIM_STATE | MIIM_ID | MIIM_SUBMENU | MIIM_STRING | MIIM_BITMAP;
        mii.dwTypeData = text;
        mii.cch = ARRAY_SIZE(text);
        if (!NtUserThunkedMenuItemInfo(handle, pos, MF_BYPOSITION, NtUserGetMenuItemInfoW, &mii, NULL))
            continue;
        (*budget)--;

        item->id = mii.wID;
        item->pos = pos;

        if (mii.fType & MFT_SEPARATOR)
        {
            item->flags = MACDRV_MENU_ITEM_SEPARATOR;
            menu->count++;
            continue;
        }

        /* The window menu's keyboard move and size modes have no use on the Mac, nor Wine's About Wine in the Mac
           Window menu */
        if (sysmenu && ((mii.wID & 0xfff0) == SC_MOVE || (mii.wID & 0xfff0) == SC_SIZE ||
                        mii.wID == SC_SCREENSAVE + 1)) continue;

        /* Pictures (an MDI child's icon and buttons in the menu bar) and owner-drawn items without text: nothing to
           show */
        if (mii.fType & MFT_BITMAP) continue;
        if (!(item->title = menu_title(text, min(mii.cch, ARRAY_SIZE(text) - 1), &item->key, &item->key_modifiers)))
            continue;

        if (mii.fState & MFS_CHECKED) item->flags |= MACDRV_MENU_ITEM_CHECKED;
        if (mii.fType & MFT_RADIOCHECK) item->flags |= MACDRV_MENU_ITEM_RADIO;
        if (mii.fState & (MFS_DISABLED | MF_DISABLED)) item->flags |= MACDRV_MENU_ITEM_DISABLED;
        if (mii.fState & MFS_DEFAULT) item->flags |= MACDRV_MENU_ITEM_DEFAULT;
        if (mii.fType & MFT_RIGHTJUSTIFY) item->flags |= MACDRV_MENU_ITEM_HELP;
        if (sysmenu) item->key = 0;  /* the window menu's Alt+F4 stays the program's */

        if (mii.hSubMenu)
            item->submenu = build_menu(mii.hSubMenu, depth - 1, budget, sysmenu);

        menu->count++;
    }

    return menu;
}


/***********************************************************************
 *              window_menu
 *
 * The menu bar of a top-level window, 0 for none.
 */
static HMENU window_menu(HWND hwnd)
{
    HMENU menu;

    if (NtUserGetWindowLongW(hwnd, GWL_STYLE) & WS_CHILD) return 0;
    if (!(menu = (HMENU)NtUserGetWindowLongPtrW(hwnd, GWLP_ID))) return 0;
    if ((INT)NtUserGetMenuItemCount(menu) < 0) return 0;
    return menu;
}


/***********************************************************************
 *              macdrv_update_window_menu
 *
 * Give the Mac menu bar the window's menu bar when it changed (SetMenu, DrawMenuBar, shown, focused). Cheap when
 * nothing did: windows without a menu bar (games) stop at the GWLP_ID check.
 */
void macdrv_update_window_menu(HWND hwnd)
{
    struct macdrv_win_data *data;
    struct macdrv_menu *menu = NULL;
    HMENU handle = window_menu(hwnd);
    UINT64 hash = 0;
    int budget = MENU_MAX_ITEMS;

    if (!handle)
    {
        if (!(data = get_win_data(hwnd))) return;
        if (data->cocoa_window && data->menu_shown)
        {
            TRACE("hwnd %p: no menu bar\n", hwnd);
            macdrv_set_window_menu(data->cocoa_window, NULL);
        }
        data->menu_shown = 0;
        release_win_data(data);
        return;
    }

    /* built before taking the window data lock: the window's thread is the one changing its menus */
    if (!(menu = build_menu(handle, MENU_MAX_DEPTH, &budget, FALSE))) return;
    hash = hash_menu(0xcbf29ce484222325ull, menu);

    if ((data = get_win_data(hwnd)))
    {
        if (data->cocoa_window && (!data->menu_shown || data->menu_hash != hash))
        {
            TRACE("hwnd %p: menu bar %p, %d items\n", hwnd, handle, menu->count);
            macdrv_set_window_menu(data->cocoa_window, menu);
            menu = NULL;
            data->menu_shown = 1;
            data->menu_hash = hash;
        }
        release_win_data(data);
    }

    macdrv_free_menu(menu);
}


/***********************************************************************
 *              query_menu_init
 *
 * Handler for QUERY_MENU_INIT queries: a menu of the window is opening in the Mac menu bar. The window prepares it
 * as for its own menu bar (WM_INITMENU, WM_INITMENUPOPUP) and the Mac menu gets its items as they are then.
 */
bool query_menu_init(HWND hwnd, macdrv_query *query)
{
    HMENU menu = query->menu_init.handle;
    DWORD style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    int budget = MENU_MAX_ITEMS;

    TRACE("hwnd %p menu %p pos %u sysmenu %d init %d\n", hwnd, menu, query->menu_init.pos,
          query->menu_init.sysmenu, query->menu_init.init_menu);

    if (style & WS_DISABLED) return false;

    if (query->menu_init.sysmenu)
    {
        if (!(style & WS_SYSMENU) || (style & WS_CHILD)) return false;
        if (!(menu = NtUserGetSystemMenu(hwnd, FALSE))) return false;

        /* as the menu tracking code does before showing a window menu */
        if (NtUserGetClassLongW(hwnd, GCL_STYLE) & CS_NOCLOSE)
            NtUserEnableMenuItem(menu, SC_CLOSE, MF_GRAYED);
        NtUserEnableMenuItem(menu, SC_SIZE, (!(style & WS_THICKFRAME) || (style & (WS_MAXIMIZE | WS_MINIMIZE))) ?
                             MF_GRAYED : MF_ENABLED);
        NtUserEnableMenuItem(menu, SC_MOVE, (style & WS_MAXIMIZE) ? MF_GRAYED : MF_ENABLED);
        NtUserEnableMenuItem(menu, SC_MINIMIZE, (!(style & WS_MINIMIZEBOX) || (style & WS_MINIMIZE)) ?
                             MF_GRAYED : MF_ENABLED);
        NtUserEnableMenuItem(menu, SC_MAXIMIZE, (!(style & WS_MAXIMIZEBOX) || (style & WS_MAXIMIZE)) ?
                             MF_GRAYED : MF_ENABLED);
        NtUserEnableMenuItem(menu, SC_RESTORE, !(style & (WS_MAXIMIZE | WS_MINIMIZE)) ? MF_GRAYED : MF_ENABLED);

        if (query->menu_init.init_menu) send_message(hwnd, WM_INITMENU, (WPARAM)menu, 0);
    }
    else
    {
        HMENU bar = window_menu(hwnd);
        if (!menu || !bar || (INT)NtUserGetMenuItemCount(menu) < 0) return false;
        if (query->menu_init.init_menu) send_message(hwnd, WM_INITMENU, (WPARAM)bar, 0);
    }

    send_message(hwnd, WM_INITMENUPOPUP, (WPARAM)menu, MAKELPARAM(query->menu_init.pos, query->menu_init.sysmenu));

    /* the window may have destroyed it */
    if ((INT)NtUserGetMenuItemCount(menu) < 0) return false;
    query->menu_init.menu = build_menu(menu, MENU_MAX_DEPTH, &budget, query->menu_init.sysmenu);
    return query->menu_init.menu != NULL;
}


/***********************************************************************
 *              macdrv_menu_command
 *
 * Handler for MENU_COMMAND events: an item of the window's menu was chosen in the Mac menu bar. The window gets
 * what Windows' menu tracking sends for it: WM_SYSCOMMAND for its window menu, WM_MENUCOMMAND for a
 * MNS_NOTIFYBYPOS menu, else WM_COMMAND (posted, as Windows does).
 */
void macdrv_menu_command(HWND hwnd, const macdrv_event *event)
{
    HMENU menu = event->menu_command.handle;
    UINT id = event->menu_command.id, pos = event->menu_command.pos, state;
    DWORD style = NtUserGetWindowLongW(hwnd, GWL_STYLE);

    TRACE("hwnd %p menu %p id %u pos %u sysmenu %d\n", hwnd, menu, id, pos, event->menu_command.sysmenu);

    if (!hwnd || (style & WS_DISABLED)) return;

    if (event->menu_command.sysmenu)
    {
        if (!(menu = NtUserGetSystemMenu(hwnd, FALSE))) return;
        state = NtUserThunkedMenuItemInfo(menu, id, MF_BYCOMMAND, NtUserGetMenuState, NULL, NULL);
        if (state == ~0u || (state & (MF_DISABLED | MF_GRAYED))) return;
        NtUserPostMessage(hwnd, WM_SYSCOMMAND, id, 0);
        return;
    }

    if ((INT)NtUserGetMenuItemCount(menu) < 0) return;

    /* The item is found where it was when the menu was shown, else by its command */
    if ((UINT)NtUserThunkedMenuItemInfo(menu, pos, MF_BYPOSITION, NtUserGetMenuItemID, NULL, NULL) == id)
        state = NtUserThunkedMenuItemInfo(menu, pos, MF_BYPOSITION, NtUserGetMenuState, NULL, NULL);
    else if (!event->menu_command.notify_by_pos)
        state = NtUserThunkedMenuItemInfo(menu, id, MF_BYCOMMAND, NtUserGetMenuState, NULL, NULL);
    else
        return;
    if (state == ~0u || (state & (MF_DISABLED | MF_GRAYED | MF_POPUP))) return;

    if (event->menu_command.notify_by_pos)
        NtUserPostMessage(hwnd, WM_MENUCOMMAND, pos, (LPARAM)menu);
    else
        NtUserPostMessage(hwnd, WM_COMMAND, id, 0);
}
