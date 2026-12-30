/*
 * MACDRV Cocoa menu bar declarations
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

#import <AppKit/AppKit.h>


@class WineWindow;


/* The Mac menu bar of a Wine process: the app menu named after the program, the Windows menu bar of the focused
   window (or of the window owning it) and a Window menu with the focused window's system menu commands. */
@interface WineMenuController : NSObject <NSMenuDelegate>

    + (WineMenuController*) sharedMenuController;

    - (void) setUpMainMenu:(NSMenu*)mainMenu appMenu:(NSMenu*)appMenu windowMenu:(NSMenu*)windowMenu
            windowMenuItem:(NSMenuItem*)windowMenuItem minimizeItem:(NSMenuItem*)minimizeItem
                  zoomItem:(NSMenuItem*)zoomItem;

    - (void) windowBecameFocused:(WineWindow*)window;
    - (void) windowWentAway:(WineWindow*)window;
    - (void) windowWillBeDestroyed:(WineWindow*)window;
    - (void) windowStateChanged:(WineWindow*)window;

    - (BOOL) isWindowsMenuKeyEquivalent:(NSEvent*)event;

@end


/* The program's name (WINEMAC_APP_NAME, its version information or its file name), nil before it's known */
extern NSString* WineAppName(void);

/* Gives the process the program's name where macOS shows it: before NSApp exists (the app menu's bold title), and
   once it does (Launch Services' display name: the menu bar, Force Quit, the app switcher) */
extern void WineApplyAppNameBeforeApp(void);
extern void WineApplyAppNameAfterApp(void);

extern void WineShowAboutPanel(void);
