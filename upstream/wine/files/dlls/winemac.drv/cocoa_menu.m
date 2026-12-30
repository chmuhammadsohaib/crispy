/*
 * MACDRV Cocoa menu bar: the program's name and its Windows menus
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

#import "config.h"
#import "macdrv.h"

#import "cocoa_app.h"
#import "cocoa_event.h"
#import "cocoa_menu.h"
#import "cocoa_window.h"

#pragma GCC diagnostic ignored "-Wdeclaration-after-statement"


/* How long a menu opening waits for its window to prepare it (WM_INITMENUPOPUP). A window that doesn't answer in
   time (its thread busy) gets its menu as it was last copied. */
static const NSTimeInterval WineMenuInitTimeout = 0.5;


static NSString* appName;
static NSString* appVersion;
static NSString* appCopyright;


NSString* WineAppName(void)
{
    return appName;
}


/***********************************************************************
 *              macdrv_set_app_info
 *
 * The program's name, version and copyright (from macdrv_init, before the Cocoa app starts).
 */
void macdrv_set_app_info(CFStringRef name, CFStringRef version, CFStringRef copyright)
{
    [appName release];
    [appVersion release];
    [appCopyright release];
    appName = name && CFStringGetLength(name) ? [(NSString*)name copy] : nil;
    appVersion = version && CFStringGetLength(version) ? [(NSString*)version copy] : nil;
    appCopyright = copyright && CFStringGetLength(copyright) ? [(NSString*)copyright copy] : nil;
}


void WineApplyAppNameBeforeApp(void)
{
    NSDictionary* info;

    if (!appName) return;

    /* An unbundled process has an info dictionary of its own (empty, or the loader's embedded one); AppKit titles
       the app menu with its CFBundleName. */
    info = [[NSBundle mainBundle] infoDictionary];
    if ([info isKindOfClass:[NSMutableDictionary class]])
    {
        @try
        {
            [(NSMutableDictionary*)info setObject:appName forKey:(NSString*)kCFBundleNameKey];
        }
        @catch (id e)
        {
        }
    }
}


void WineApplyAppNameAfterApp(void)
{
    typedef CFTypeRef (*GetCurrentApplicationASN)(void);
    typedef OSStatus (*SetApplicationInformationItem)(int, CFTypeRef, CFStringRef, CFTypeRef, CFDictionaryRef*);
    CFBundleRef launchServices;
    GetCurrentApplicationASN getASN;
    SetApplicationInformationItem setItem;
    CFStringRef* displayNameKey;
    CFTypeRef asn;

    if (!appName) return;

    /* Launch Services' display name of the process: the bold app menu title, Force Quit, the app switcher. There is
       no public API for an unbundled process (the Dock still names its tile after the executable). It works only
       once the process has checked in, which NSApp's creation does. */
    launchServices = CFBundleGetBundleWithIdentifier(CFSTR("com.apple.LaunchServices"));
    if (!launchServices) return;
    getASN = CFBundleGetFunctionPointerForName(launchServices, CFSTR("_LSGetCurrentApplicationASN"));
    setItem = CFBundleGetFunctionPointerForName(launchServices, CFSTR("_LSSetApplicationInformationItem"));
    displayNameKey = CFBundleGetDataPointerForName(launchServices, CFSTR("_kLSDisplayNameKey"));
    if (!getASN || !setItem || !displayNameKey || !*displayNameKey) return;

    if ((asn = getASN()))
        setItem(-2 /* the current session */, asn, *displayNameKey, (CFStringRef)appName, NULL);
}


/* The app menu's About: the program's name, icon, version and copyright */
void WineShowAboutPanel(void)
{
    NSMutableDictionary* options = [NSMutableDictionary dictionary];

    if (appName) options[NSAboutPanelOptionApplicationName] = appName;
    if ([NSApp applicationIconImage]) options[NSAboutPanelOptionApplicationIcon] = [NSApp applicationIconImage];
    options[NSAboutPanelOptionApplicationVersion] = appVersion ? appVersion : @"";
    options[NSAboutPanelOptionVersion] = @"";
    if (appCopyright)
        options[NSAboutPanelOptionCredits] = [[[NSAttributedString alloc] initWithString:appCopyright] autorelease];
    [NSApp orderFrontStandardAboutPanelWithOptions:options];
}


/* What choosing an item does: the window it goes to and how it finds the item there */
@interface WineMenuAction : NSObject
{
    WineWindow* owner;
}
@property (retain, nonatomic) WineWindow* owner;
@property (assign, nonatomic) void* handle;
@property (assign, nonatomic) unsigned int itemID;
@property (assign, nonatomic) unsigned int pos;
@property (assign, nonatomic) BOOL sysmenu;
@property (assign, nonatomic) BOOL notifyByPos;
@property (assign, nonatomic) BOOL enabled;
@end

@implementation WineMenuAction
@synthesize owner, handle, itemID, pos, sysmenu, notifyByPos, enabled;
    - (void) dealloc
    {
        [owner release];
        [super dealloc];
    }
@end


/* A Windows popup menu in the Mac menu bar: refilled from its window whenever it opens */
@interface WineMenu : NSMenu
{
    WineWindow* owner;
}
@property (retain, nonatomic) WineWindow* owner;
@property (assign, nonatomic) void* handle;
@property (assign, nonatomic) unsigned int pos;
@property (assign, nonatomic) BOOL topLevel;
@end

@implementation WineMenu
@synthesize owner, handle, pos, topLevel;
    - (void) dealloc
    {
        [owner release];
        [super dealloc];
    }
@end


/* A window's menu bar: the menu bar items it gives the Mac menu bar */
@interface WineMenuBar : NSObject
{
    NSArray* items;
    NSMenuItem* helpItem;
}
@property (copy, nonatomic) NSArray* items;
@property (retain, nonatomic) NSMenuItem* helpItem;
@end

@implementation WineMenuBar
@synthesize items, helpItem;
    - (void) dealloc
    {
        [items release];
        [helpItem release];
        [super dealloc];
    }
@end


@interface WineMenuController ()
{
    NSMenu* mainMenu;
    NSMenu* appMenu;
    NSMenu* windowMenu;
    NSMenuItem* windowMenuItem;
    NSMenuItem* minimizeItem;
    NSMenuItem* zoomItem;

    WineWindow* menuWindow;     /* the focused window */
    WineMenuBar* installedBar;  /* the menu bar in the Mac menu bar */
    NSArray* installedItems;
    NSMutableArray* systemItems;    /* the focused window's system menu commands in the Window menu */

    NSInteger openMenus;
    BOOL needsUpdate;
}
@end


@implementation WineMenuController

    + (WineMenuController*) sharedMenuController
    {
        static WineMenuController* controller;
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            controller = [[WineMenuController alloc] init];
        });
        return controller;
    }

    - (id) init
    {
        self = [super init];
        if (self)
        {
            systemItems = [[NSMutableArray alloc] init];
            [[NSNotificationCenter defaultCenter] addObserver:self
                                                     selector:@selector(menuTrackingEnded:)
                                                         name:NSMenuDidEndTrackingNotification
                                                       object:nil];
        }
        return self;
    }

    - (void) dealloc
    {
        [mainMenu release];
        [appMenu release];
        [windowMenu release];
        [windowMenuItem release];
        [minimizeItem release];
        [zoomItem release];
        [menuWindow release];
        [installedBar release];
        [installedItems release];
        [systemItems release];
        [super dealloc];
    }

    - (void) setUpMainMenu:(NSMenu*)newMainMenu appMenu:(NSMenu*)newAppMenu windowMenu:(NSMenu*)newWindowMenu
            windowMenuItem:(NSMenuItem*)newWindowMenuItem minimizeItem:(NSMenuItem*)newMinimizeItem
                  zoomItem:(NSMenuItem*)newZoomItem
    {
        [mainMenu release];
        [appMenu release];
        [windowMenu release];
        [windowMenuItem release];
        [minimizeItem release];
        [zoomItem release];
        mainMenu = [newMainMenu retain];
        appMenu = [newAppMenu retain];
        windowMenu = [newWindowMenu retain];
        windowMenuItem = [newWindowMenuItem retain];
        minimizeItem = [newMinimizeItem retain];
        zoomItem = [newZoomItem retain];
        windowMenu.delegate = self;
        [installedBar release];
        installedBar = nil;
        [installedItems release];
        installedItems = nil;
        [self updateMainMenu];
    }


    /*
     * Building Mac menus from Windows ones
     */

    - (NSMenuItem*) itemFromMenuItem:(const struct macdrv_menu_item*)src menu:(const struct macdrv_menu*)menu
                               owner:(WineWindow*)owner sysmenu:(BOOL)sysmenu
    {
        NSString* title = (NSString*)src->title;
        NSString* key = @"";
        NSMenuItem* item;

        if (src->key)
            key = [NSString stringWithCharacters:&src->key length:1];

        item = [[[NSMenuItem alloc] initWithTitle:title ? title : @"" action:NULL keyEquivalent:key] autorelease];
        if (src->key)
        {
            NSEventModifierFlags mask = 0;
            if (src->key_modifiers & MACDRV_MENU_KEY_CONTROL) mask |= NSEventModifierFlagControl;
            if (src->key_modifiers & MACDRV_MENU_KEY_SHIFT) mask |= NSEventModifierFlagShift;
            if (src->key_modifiers & MACDRV_MENU_KEY_OPTION) mask |= NSEventModifierFlagOption;
            item.keyEquivalentModifierMask = mask;
        }
        item.enabled = !(src->flags & MACDRV_MENU_ITEM_DISABLED);
        /* radio items too: the Mac marks the chosen one of a group with a check mark */
        if (src->flags & MACDRV_MENU_ITEM_CHECKED)
            item.state = NSControlStateValueOn;
        if ((src->flags & MACDRV_MENU_ITEM_DEFAULT) && title)
        {
            NSFont* font = [[NSFontManager sharedFontManager] convertFont:[NSFont menuFontOfSize:0]
                                                              toHaveTrait:NSBoldFontMask];
            item.attributedTitle = [[[NSAttributedString alloc] initWithString:title
                                                                    attributes:@{NSFontAttributeName: font}] autorelease];
        }

        if (src->submenu)
        {
            WineMenu* submenu = [self menuWithTitle:title handle:src->submenu->handle pos:src->pos owner:owner];
            if (src->submenu->filled)
                [self fillMenu:submenu from:src->submenu owner:owner sysmenu:sysmenu];
            item.submenu = submenu;
        }
        else
        {
            WineMenuAction* action = [[[WineMenuAction alloc] init] autorelease];
            action.owner = owner;
            action.handle = menu->handle;
            action.itemID = src->id;
            action.pos = src->pos;
            action.sysmenu = sysmenu;
            action.notifyByPos = menu->notify_by_pos;
            action.enabled = !(src->flags & MACDRV_MENU_ITEM_DISABLED);
            item.representedObject = action;
            item.target = self;
            item.action = @selector(chooseMenuItem:);
        }

        return item;
    }

    - (WineMenu*) menuWithTitle:(NSString*)title handle:(void*)handle pos:(unsigned int)pos owner:(WineWindow*)owner
    {
        WineMenu* menu = [[[WineMenu alloc] initWithTitle:title ? title : @""] autorelease];
        menu.autoenablesItems = NO;
        menu.delegate = self;
        menu.handle = handle;
        menu.pos = pos;
        menu.owner = owner;
        return menu;
    }

    /* The Mac menu's items from the Windows menu's: separators only between items */
    - (void) fillMenu:(NSMenu*)menu from:(const struct macdrv_menu*)src owner:(WineWindow*)owner sysmenu:(BOOL)sysmenu
    {
        BOOL separator = NO;
        int i;

        [menu removeAllItems];
        for (i = 0; i < src->count; i++)
        {
            const struct macdrv_menu_item* item = &src->items[i];

            if (item->flags & MACDRV_MENU_ITEM_SEPARATOR)
            {
                separator = menu.numberOfItems > 0;
                continue;
            }
            if (separator)
                [menu addItem:[NSMenuItem separatorItem]];
            separator = NO;
            [menu addItem:[self itemFromMenuItem:item menu:src owner:owner sysmenu:sysmenu]];
        }
    }

    - (WineMenuBar*) menuBarFromMenu:(const struct macdrv_menu*)src owner:(WineWindow*)owner
    {
        WineMenuBar* bar = [[[WineMenuBar alloc] init] autorelease];
        NSMutableArray* items = [NSMutableArray array];
        int i;

        for (i = 0; i < src->count; i++)
        {
            const struct macdrv_menu_item* item = &src->items[i];
            NSMenuItem* menuItem;

            if (item->flags & MACDRV_MENU_ITEM_SEPARATOR) continue;

            if (item->submenu)
            {
                menuItem = [self itemFromMenuItem:item menu:src owner:owner sysmenu:NO];
                ((WineMenu*)menuItem.submenu).topLevel = YES;
            }
            else
            {
                /* A command in the menu bar itself: a menu with just that command */
                WineMenu* submenu = [self menuWithTitle:(NSString*)item->title handle:NULL pos:item->pos owner:owner];
                [submenu addItem:[self itemFromMenuItem:item menu:src owner:owner sysmenu:NO]];
                menuItem = [[[NSMenuItem alloc] initWithTitle:(NSString*)item->title action:NULL keyEquivalent:@""] autorelease];
                menuItem.submenu = submenu;
                menuItem.enabled = !(item->flags & MACDRV_MENU_ITEM_DISABLED);
            }
            [items addObject:menuItem];

            if (i == src->count - 1 && items.count > 1)
            {
                NSString* title = (NSString*)item->title;
                if ((item->flags & MACDRV_MENU_ITEM_HELP) || [title caseInsensitiveCompare:@"Help"] == NSOrderedSame ||
                    [title isEqualToString:@"?"])
                    bar.helpItem = menuItem;
            }
        }

        bar.items = items;
        return bar;
    }


    /*
     * Which window's menu bar the Mac menu bar shows
     */

    /* The focused window's menu bar, else that of the window owning it (a tool window, a modeless dialog), unless
       that window is disabled (a modal dialog's owner): its commands would go to a window that can't take them. */
    - (WineWindow*) menuBarWindow
    {
        WineWindow* window = menuWindow;
        int depth;

        for (depth = 0; window && depth < 16; depth++)
        {
            if (window.disabled || window.closing) return nil;
            if (window.wineMenuBar) return window;
            window = [window menuOwnerWindow];
        }
        return nil;
    }

    - (void) updateMainMenu
    {
        WineWindow* window;
        WineMenuBar* bar;
        NSMenuItem* item;
        NSInteger index;

        if (!mainMenu) return;
        if (openMenus > 0)
        {
            /* not while one of its menus is open: after it closes */
            needsUpdate = YES;
            return;
        }
        needsUpdate = NO;

        window = [self menuBarWindow];
        bar = window.wineMenuBar;
        if (bar == installedBar) return;

        /* Only the items given before are taken out: others (an overlay's menu) stay */
        for (item in installedItems)
        {
            if (item.menu == mainMenu)
                [mainMenu removeItem:item];
        }

        index = [mainMenu indexOfItemWithSubmenu:appMenu];
        index = index < 0 ? 0 : index + 1;
        for (item in bar.items)
        {
            if (item == bar.helpItem) continue;
            [mainMenu insertItem:item atIndex:index++];
        }
        if (bar.helpItem)
        {
            /* the Mac's order: ... Window, Help */
            NSInteger windowIndex = [mainMenu indexOfItem:windowMenuItem];
            [mainMenu insertItem:bar.helpItem atIndex:windowIndex >= 0 ? windowIndex + 1 : mainMenu.numberOfItems];
        }

        [installedItems release];
        installedItems = [bar.items copy];
        [installedBar release];
        installedBar = [bar retain];
    }

    - (void) setMenuWindow:(WineWindow*)window
    {
        if (window != menuWindow)
        {
            [menuWindow release];
            menuWindow = [window retain];
        }
        [self updateMainMenu];
    }

    - (void) windowBecameFocused:(WineWindow*)window
    {
        [self setMenuWindow:window];
    }

    - (void) windowWentAway:(WineWindow*)window
    {
        WineWindow* next = nil;

        if (window != menuWindow) return;

        /* the frontmost other window of the process, until another one is focused */
        for (NSWindow* other in [NSApp orderedWindows])
        {
            if (other != window && [other isKindOfClass:[WineWindow class]] && [other isVisible] &&
                ![(WineWindow*)other closing])
            {
                next = (WineWindow*)other;
                break;
            }
        }
        [self setMenuWindow:next];
    }

    - (void) windowWillBeDestroyed:(WineWindow*)window
    {
        /* The window's menus hold it (to send it their commands): let it go */
        window.wineMenuBar = nil;
        if (window == menuWindow && !openMenus)
            [self removeSystemItems];
        [self windowWentAway:window];
        if (installedBar && ![self menuBarWindow])
            [self updateMainMenu];
    }

    - (void) windowStateChanged:(WineWindow*)window
    {
        if (menuWindow)
            [self updateMainMenu];
    }

    - (void) window:(WineWindow*)window setMenu:(const struct macdrv_menu*)menu
    {
        if (window.closing) return;
        window.wineMenuBar = menu ? [self menuBarFromMenu:menu owner:window] : nil;
        if (menuWindow)
            [self updateMainMenu];
    }


    /*
     * Opening menus and choosing items
     */

    - (struct macdrv_menu*) initMenu:(void*)handle pos:(unsigned int)pos sysmenu:(BOOL)sysmenu
                            initMenu:(BOOL)initMenu owner:(WineWindow*)owner query:(macdrv_query**)outQuery
    {
        macdrv_query* query = macdrv_create_query();

        query->type = QUERY_MENU_INIT;
        query->window = [owner retain];
        query->menu_init.handle = handle;
        query->menu_init.pos = pos;
        query->menu_init.sysmenu = sysmenu;
        query->menu_init.init_menu = initMenu;
        *outQuery = query;

        if ([owner.queue query:query timeout:WineMenuInitTimeout])
            return query->menu_init.menu;
        return NULL;
    }

    /* AppKit's Minimize and Zoom, with the Minimize All and Zoom All it adds as their alternates */
    - (void) hideAppKitWindowItems:(BOOL)hide
    {
        for (NSMenuItem* item in windowMenu.itemArray)
        {
            if (item == minimizeItem || item == zoomItem ||
                (item.isAlternate && (item.action == @selector(miniaturizeAll:) || item.action == @selector(zoomAll:))))
                item.hidden = hide;
        }
    }

    - (void) removeSystemItems
    {
        for (NSMenuItem* item in systemItems)
        {
            if (item.menu == windowMenu)
                [windowMenu removeItem:item];
        }
        [systemItems removeAllObjects];
        [self hideAppKitWindowItems:NO];
    }

    - (void) updateSystemItems
    {
        WineWindow* window = menuWindow;
        struct macdrv_menu* menu;
        macdrv_query* query;
        NSMenu* scratch;
        NSInteger index = 0;

        [self removeSystemItems];

        if (!window || window.closing || ![window isVisible]) return;

        menu = [self initMenu:NULL pos:0 sysmenu:YES initMenu:YES owner:window query:&query];
        if (menu && menu->count)
        {
            scratch = [[NSMenu alloc] initWithTitle:@""];
            [self fillMenu:scratch from:menu owner:window sysmenu:YES];
            if (scratch.numberOfItems)
            {
                NSArray* items = [[scratch.itemArray copy] autorelease];
                [scratch removeAllItems];
                for (NSMenuItem* item in items)
                {
                    [windowMenu insertItem:item atIndex:index++];
                    [systemItems addObject:item];
                }
                NSMenuItem* separator = [NSMenuItem separatorItem];
                [windowMenu insertItem:separator atIndex:index];
                [systemItems addObject:separator];

                /* the window's own Minimize and Maximize/Restore replace AppKit's */
                [self hideAppKitWindowItems:YES];
            }
            [scratch release];
        }
        macdrv_release_query(query);
    }

    - (void) menuNeedsUpdate:(NSMenu*)menu
    {
        WineMenu* wineMenu;
        struct macdrv_menu* src;
        macdrv_query* query;

        if (menu == windowMenu)
        {
            [self updateSystemItems];
            return;
        }
        if (![menu isKindOfClass:[WineMenu class]]) return;
        wineMenu = (WineMenu*)menu;
        if (!wineMenu.handle || !wineMenu.owner || wineMenu.owner.closing) return;

        src = [self initMenu:wineMenu.handle pos:wineMenu.pos sysmenu:NO initMenu:wineMenu.topLevel
                       owner:wineMenu.owner query:&query];
        if (src)
            [self fillMenu:wineMenu from:src owner:wineMenu.owner sysmenu:NO];
        macdrv_release_query(query);
    }

    - (void) menuWillOpen:(NSMenu*)menu
    {
        openMenus++;
    }

    /* A safety net for the count of open menus: the menu bar's tracking ended, none is open */
    - (void) menuTrackingEnded:(NSNotification*)note
    {
        if (note.object != mainMenu || !openMenus) return;
        openMenus = 0;
        if (needsUpdate)
        {
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!openMenus && needsUpdate)
                    [self updateMainMenu];
            });
        }
    }

    - (void) menuDidClose:(NSMenu*)menu
    {
        if (openMenus > 0) openMenus--;
        if (!openMenus && needsUpdate)
        {
            /* after AppKit is done with the menu */
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!openMenus && needsUpdate)
                    [self updateMainMenu];
            });
        }
    }

    static BOOL menuHasKey(NSMenu* menu, NSString* chars, NSEventModifierFlags modifiers, int depth)
    {
        NSEventModifierFlags mask = NSEventModifierFlagCommand | NSEventModifierFlagControl |
                                    NSEventModifierFlagOption | NSEventModifierFlagShift;

        for (NSMenuItem* item in menu.itemArray)
        {
            if (item.submenu && depth < 16 && menuHasKey(item.submenu, chars, modifiers, depth + 1))
                return YES;
            if (item.keyEquivalent.length && [item.keyEquivalent caseInsensitiveCompare:chars] == NSOrderedSame &&
                (item.keyEquivalentModifierMask & mask) == (modifiers & mask))
                return YES;
        }
        return NO;
    }

    /* The Windows menus' key equivalents are only shown: whether a key-down is one of them, which the window gets
       instead of AppKit (its accelerator table and key handling see it as on Windows) */
    - (BOOL) isWindowsMenuKeyEquivalent:(NSEvent*)event
    {
        NSString* chars;

        if (!installedItems.count) return NO;
        chars = [event charactersIgnoringModifiers];
        if (!chars.length) return NO;
        for (NSMenuItem* item in installedItems)
        {
            if (item.submenu && menuHasKey(item.submenu, chars, event.modifierFlags, 0))
                return YES;
        }
        return NO;
    }

    /* The Window menu keeps its own key equivalents (Enter Full Screen), and needs no update to look them up */
    - (BOOL) menuHasKeyEquivalent:(NSMenu*)menu forEvent:(NSEvent*)event target:(id*)target action:(SEL*)action
    {
        NSEventModifierFlags mask = NSEventModifierFlagCommand | NSEventModifierFlagControl |
                                    NSEventModifierFlagOption | NSEventModifierFlagShift;
        NSString* chars;

        if (menu != windowMenu) return NO;

        chars = [[event charactersIgnoringModifiers] lowercaseString];
        for (NSMenuItem* item in menu.itemArray)
        {
            if ([systemItems containsObject:item] || !item.keyEquivalent.length || !item.enabled || item.hidden)
                continue;
            if ([item.keyEquivalent isEqualToString:chars] &&
                (item.keyEquivalentModifierMask & mask) == (event.modifierFlags & mask))
            {
                *target = item.target;
                *action = item.action;
                return YES;
            }
        }
        return NO;
    }

    /* For items in a menu that enables its items itself (the Window menu): the Windows item's state */
    - (BOOL) validateMenuItem:(NSMenuItem*)item
    {
        WineMenuAction* action = item.representedObject;
        if (item.action == @selector(chooseMenuItem:) && [action isKindOfClass:[WineMenuAction class]])
            return action.enabled;
        return YES;
    }

    - (void) chooseMenuItem:(id)sender
    {
        WineMenuAction* action = [sender representedObject];
        macdrv_event* event;

        if (![action isKindOfClass:[WineMenuAction class]] || !action.owner || action.owner.closing) return;

        event = macdrv_create_event(MENU_COMMAND, action.owner);
        event->menu_command.handle = action.handle;
        event->menu_command.id = action.itemID;
        event->menu_command.pos = action.pos;
        event->menu_command.sysmenu = action.sysmenu;
        event->menu_command.notify_by_pos = action.notifyByPos;
        [action.owner.queue postEvent:event];
        macdrv_release_event(event);
    }

@end


/***********************************************************************
 *              macdrv_free_menu
 */
void macdrv_free_menu(struct macdrv_menu *menu)
{
    int i;

    if (!menu) return;
    for (i = 0; i < menu->count; i++)
    {
        if (menu->items[i].title) CFRelease(menu->items[i].title);
        macdrv_free_menu(menu->items[i].submenu);
    }
    free(menu->items);
    free(menu);
}


/***********************************************************************
 *              macdrv_set_window_menu
 *
 * Give the Mac menu bar a window's Windows menu bar (NULL: it has none). Takes ownership of menu.
 */
void macdrv_set_window_menu(WineWindow *window, struct macdrv_menu *menu)
{
    [window retain];
    OnMainThreadAsync(^{
        [[WineMenuController sharedMenuController] window:window setMenu:menu];
        macdrv_free_menu(menu);
        [window release];
    });
}
