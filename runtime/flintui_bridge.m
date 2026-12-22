// flintui_bridge.m — the ONLY native (macOS) code in Flint UI.
//
// Everything here is a thin, typed translation layer: create a native
// view, attach it to a parent, set its text/frame, run the app. All
// policy -- layout, state, view composition -- lives in Flint
// (std/flintui.fl). This file must never grow business logic; if a
// feature needs a decision, it belongs on the Flint side.
//
// Memory: compiled without ARC on purpose. Every view returned here is
// owned by its superview (AppKit retains arranged subviews), so no
// explicit retain/release bookkeeping is needed for app-lifetime UI.
// Callbacks are stored as raw function pointers via associated objects
// with ASSIGN policy: the Flint side owns the callback's lifetime.

#import <AppKit/AppKit.h>
#import <objc/runtime.h>

// Flint-side dispatcher (defined in std/flintui.fl). Callbacks cross the
// bridge by integer id, never as raw function pointers: a Flint fn value
// is a closure descriptor (code + env), not a code pointer, and calling
// the descriptor faults (measured: SIGBUS executing __DATA_CONST).
extern void fui_dispatch(int64_t id);

@interface FuiTarget : NSObject
- (void)onClick:(id)sender;
@end

static const char* kFuiCbKey = "fui.cb";

@implementation FuiTarget
- (void)onClick:(id)sender {
    int64_t cbId = (int64_t)objc_getAssociatedObject(sender, kFuiCbKey);
    fui_dispatch(cbId);
}
@end

static FuiTarget* fuiSharedTarget(void) {
    static FuiTarget* t = nil;
    if (!t) t = [[FuiTarget alloc] init];
    return t;
}

static NSWindow* gWindow = nil;

static void fui_add_to_parent(NSView* parent, NSView* child) {
    if ([parent isKindOfClass:[NSStackView class]]) {
        [(NSStackView*)parent addArrangedSubview:child];
    } else if (parent == [gWindow contentView]) {
        // Root stack: pin to the window edges so resizing just works.
        [child setTranslatesAutoresizingMaskIntoConstraints:NO];
        [parent addSubview:child];
        [NSLayoutConstraint activateConstraints:@[
            [child.topAnchor constraintEqualToAnchor:parent.topAnchor],
            [child.bottomAnchor constraintEqualToAnchor:parent.bottomAnchor],
            [child.leftAnchor constraintEqualToAnchor:parent.leftAnchor],
            [child.rightAnchor constraintEqualToAnchor:parent.rightAnchor],
        ]];
    } else {
        [child setFrame:NSMakeRect(20, 20, 240, 28)];
        [parent addSubview:child];
    }
}

void* fui_app_new(const char* title) {
    NSApplication* app = [NSApplication sharedApplication];
    [app setActivationPolicy:NSApplicationActivationPolicyRegular];
    NSString* appName = title ? [NSString stringWithUTF8String:title] : @"Flint";
    // Minimal native menu bar: app menu with Quit (Cmd-Q), like real Macs.
    NSMenu* mainMenu = [[NSMenu alloc] init];
    NSMenuItem* appItem = [[NSMenuItem alloc] init];
    NSMenu* appMenu = [[NSMenu alloc] init];
    NSMenuItem* quitItem = [[NSMenuItem alloc] initWithTitle:
        [NSString stringWithFormat:@"Quit %@", appName]
        action:@selector(terminate:) keyEquivalent:@"q"];
    [appMenu addItem:quitItem];
    [appItem setSubmenu:appMenu];
    [mainMenu addItem:appItem];
    [app setMainMenu:mainMenu];
    NSWindow* w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 480, 320)
        styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                  NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable)
        backing:NSBackingStoreBuffered defer:NO];
    [w setTitle:appName];
    [w center];
    gWindow = w;
    return (void*)w;
}

void* fui_window_content(void* win) {
    return (void*)[(NSWindow*)win contentView];
}

static void* fui_stack(void* parent, double spacing, NSUserInterfaceLayoutOrientation orient) {
    NSStackView* s = [[NSStackView alloc] init];
    [s setOrientation:orient];
    [s setSpacing:spacing];
    [s setAlignment:NSLayoutAttributeCenterX];
    fui_add_to_parent((NSView*)parent, s);
    return (void*)s;
}

void* fui_vstack(void* parent, double spacing) {
    return fui_stack(parent, spacing, NSUserInterfaceLayoutOrientationVertical);
}

void* fui_hstack(void* parent, double spacing) {
    NSStackView* s = (NSStackView*)fui_stack(parent, spacing, NSUserInterfaceLayoutOrientationHorizontal);
    [s setAlignment:NSLayoutAttributeCenterY];
    return (void*)s;
}

void* fui_label(void* parent, const char* text) {
    NSTextField* t = [NSTextField labelWithString:
        text ? [NSString stringWithUTF8String:text] : @""];
    [t setAlignment:NSTextAlignmentCenter];
    fui_add_to_parent((NSView*)parent, t);
    return (void*)t;
}

void* fui_button(void* parent, const char* title, int64_t cbId) {
    NSButton* b = [NSButton buttonWithTitle:
        title ? [NSString stringWithUTF8String:title] : @"Button"
        target:fuiSharedTarget() action:@selector(onClick:)];
    [b setBezelStyle:NSBezelStyleRounded];
    objc_setAssociatedObject(b, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
    fui_add_to_parent((NSView*)parent, b);
    return (void*)b;
}

void* fui_textfield(void* parent, const char* placeholder) {
    NSTextField* t = [[NSTextField alloc] init];
    [t setPlaceholderString:
        placeholder ? [NSString stringWithUTF8String:placeholder] : @""];
    fui_add_to_parent((NSView*)parent, t);
    return (void*)t;
}

void fui_set_text(void* view, const char* text) {
    NSString* s = text ? [NSString stringWithUTF8String:text] : @"";
    if ([(id)view isKindOfClass:[NSTextField class]])
        [(NSTextField*)view setStringValue:s];
    else if ([(id)view isKindOfClass:[NSButton class]])
        [(NSButton*)view setTitle:s];
}

void fui_set_frame(void* view, double x, double y, double w, double h) {
    [(NSView*)view setFrame:NSMakeRect(x, y, w, h)];
}

void fui_run(void) {
    NSApplication* app = [NSApplication sharedApplication];
    [app activateIgnoringOtherApps:YES];
    [gWindow makeKeyAndOrderFront:nil];
    [app run];
}
