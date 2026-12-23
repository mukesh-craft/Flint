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
#import <WebKit/WebKit.h>
#import <QuartzCore/QuartzCore.h>
#import <ImageIO/ImageIO.h>
#import <objc/runtime.h>
const char* kFuiCbKey = "fui.cb";
const char* kFuiAllitemsKey = "fui.allitems";
const char* kFuiArgKey = "fui.arg";
const char* kFuiDragendcbKey = "fui.dragendcb";
const char* kFuiDragtextKey = "fui.dragtext";
const char* kFuiDroppedKey = "fui.dropped";
const char* kFuiDsKey = "fui.ds";
const char* kFuiEditableKey = "fui.editable";
const char* kFuiFieldKey = "fui.field";
const char* kFuiFilterKey = "fui.filter";
const char* kFuiGdsKey = "fui.gds";
const char* kFuiGradKey = "fui.grad";
const char* kFuiPadconsKey = "fui.padcons";
const char* kFuiRootKey = "fui.root";
const char* kFuiStackalignKey = "fui.stackalign";
const char* kFuiSvKey = "fui.sv";
const char* kFuiTbidsKey = "fui.tbids";
const char* kFuiTbitemsKey = "fui.tbitems";
const char* kFuiTbwinKey = "fui.tbwin";
const char* kFuiTdsKey = "fui.tds";
const char* kFuiTvKey = "fui.tv";
const char* kFuiVcKey = "fui.vc";


// Flint-side dispatcher (defined in std/flintui.fl). Callbacks cross the
// bridge by integer id, never as raw function pointers: a Flint fn value
// is a closure descriptor (code + env), not a code pointer, and calling
// the descriptor faults (measured: SIGBUS executing __DATA_CONST).
extern void fui_dispatch_arg(int64_t id, int64_t arg);

// Layer-backed image views created offscreen (e.g. inside a tab that
// is not selected yet) never draw their image when the tab is shown.
// Forcing a display pass on entering a window fixes that whole class.
@interface FuiImageView : NSImageView
@end

@implementation FuiImageView
- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    [self setNeedsDisplay:YES];
    if ([self layer]) [[self layer] setNeedsDisplay];
}
@end

// Draggable + drop-target view: drags its payload string out, and
// accepts dropped strings (read back with fui_drop_get).
@interface FuiDragView : NSView <NSDraggingSource>
@end

@implementation FuiDragView
- (void)mouseDown:(NSEvent*)event {
    NSString* payload = objc_getAssociatedObject(self, kFuiDragtextKey);
    if (![payload length]) {
        [super mouseDown:event];
        return;
    }
    NSPasteboardItem* item = [[NSPasteboardItem alloc] init];
    [item setString:payload forType:NSPasteboardTypeString];
    NSDraggingItem* di = [[NSDraggingItem alloc] initWithPasteboardWriter:item];
    [di setDraggingFrame:[self bounds] contents:nil];
    [self beginDraggingSessionWithItems:@[di] event:event source:self];
}
- (NSDragOperation)draggingSession:(NSDraggingSession*)session
    sourceOperationMaskForDraggingContext:(NSDraggingContext)context {
    (void)session; (void)context;
    return NSDragOperationCopy;
}
- (void)draggingSession:(NSDraggingSession*)session
    endedAtPoint:(NSPoint)screenPoint operation:(NSDragOperation)op {
    (void)session; (void)screenPoint; (void)op;
    int64_t cb = (int64_t)objc_getAssociatedObject(self, kFuiDragendcbKey);
    if (cb) fui_dispatch_arg(cb, 0);
}
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
    (void)sender;
    return NSDragOperationCopy;
}
- (BOOL)prepareForDragOperation:(id<NSDraggingInfo>)sender {
    (void)sender;
    return YES;
}
- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
    NSString* s = [[sender draggingPasteboard] stringForType:NSPasteboardTypeString];
    objc_setAssociatedObject(self, kFuiDroppedKey,
        s ? s : @"", OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    int64_t cb = (int64_t)objc_getAssociatedObject(self, kFuiCbKey);
    if (cb) fui_dispatch_arg(cb, 0);
    return YES;
}
@end

@interface FuiTarget : NSObject
- (void)onClick:(id)sender;
@end


@implementation FuiTarget
- (void)onClick:(id)sender {
    int64_t cbId = (int64_t)objc_getAssociatedObject(sender, kFuiCbKey);
    int64_t arg = (int64_t)objc_getAssociatedObject(sender, kFuiArgKey);
    // Segmented controls report the live selection as the argument.
    if ([sender isKindOfClass:[NSSegmentedControl class]])
        arg = (int64_t)[(NSSegmentedControl*)sender selectedSegment];
    else if ([sender isKindOfClass:[NSPopUpButton class]])
        arg = (int64_t)[(NSPopUpButton*)sender indexOfSelectedItem];
    fui_dispatch_arg(cbId, arg);
}
@end

static FuiTarget* fuiSharedTarget(void) {
    static FuiTarget* t = nil;
    if (!t) t = [[FuiTarget alloc] init];
    return t;
}

static NSWindow* gWindow = nil;
static NSMenu* gMainMenu = nil;
static NSMutableArray* gCards = nil;
static void fui_refresh_card(NSView* v);
static void fui_apply_cross_fill(NSStackView* s, NSView* child);

static void fui_add_to_parent(NSView* parent, NSView* child) {
    if ([parent isKindOfClass:[NSStackView class]]) {
        [(NSStackView*)parent addArrangedSubview:child];
        NSNumber* want = objc_getAssociatedObject(parent, kFuiStackalignKey);
        if (want && [want integerValue] == 3) {
            [(NSStackView*)parent setAlignment:[(NSStackView*)parent orientation] == NSUserInterfaceLayoutOrientationVertical ? NSLayoutAttributeWidth : NSLayoutAttributeHeight];
            fui_apply_cross_fill((NSStackView*)parent, child);
        }
    } else if ([parent isKindOfClass:[NSSplitView class]]) {
        // Split panes keep the size they are given; the split view
        // divides the rest proportionally on resize (adjustSubviews).
        [child setFrame:NSMakeRect(0, 0, 220, 320)];
        [(NSSplitView*)parent addSubview:child];
        [(NSSplitView*)parent adjustSubviews];
    } else if (parent == [[parent window] contentView]) {
        // Root stack: pin to the window edges so resizing just works.
        // Constraints are kept so fui_set_padding can inset them later
        // (alignmentRectInsets is readonly in AppKit).
        [child setTranslatesAutoresizingMaskIntoConstraints:NO];
        [parent addSubview:child];
        NSArray* cons = @[
            [child.topAnchor constraintEqualToAnchor:parent.topAnchor],
            [child.bottomAnchor constraintEqualToAnchor:parent.bottomAnchor],
            [child.leftAnchor constraintEqualToAnchor:parent.leftAnchor],
            [child.rightAnchor constraintEqualToAnchor:parent.rightAnchor],
        ];
        [NSLayoutConstraint activateConstraints:cons];
        objc_setAssociatedObject(child, kFuiPadconsKey, cons, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    } else {
        [child setFrame:NSMakeRect(20, 20, 240, 28)];
        [parent addSubview:child];
    }
}

void* fui_app_new(const char* title, double width, double height) {
    NSCAssert([NSThread isMainThread], @"Flint UI must run on the main thread");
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
    gMainMenu = mainMenu;
    NSWindow* w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, width > 0 ? width : 480, height > 0 ? height : 320)
        styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                  NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable)
        backing:NSBackingStoreBuffered defer:NO];
    [w setTitle:appName];
    [w center];
    if (!gWindow) gWindow = w;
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

void* fui_button(void* parent, const char* title, int64_t cbId, int64_t arg) {
    NSButton* b = [NSButton buttonWithTitle:
        title ? [NSString stringWithUTF8String:title] : @"Button"
        target:fuiSharedTarget() action:@selector(onClick:)];
    [b setBezelStyle:NSBezelStyleRounded];
    objc_setAssociatedObject(b, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
    objc_setAssociatedObject(b, kFuiArgKey, (id)(uintptr_t)arg, OBJC_ASSOCIATION_ASSIGN);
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

static BOOL fuiSuppressTextChange = NO;

@class FuiListDS;

@interface FuiTextDelegate : NSObject <NSTextViewDelegate, NSTextFieldDelegate, NSSearchFieldDelegate>
@end

@implementation FuiTextDelegate
- (void)controlTextDidChange:(NSNotification*)n {
    [self textDidChange:n];
}
- (void)textDidChange:(NSNotification*)n {
    if (fuiSuppressTextChange) return;
    id field = [n object];
    // Searchable list: filter the associated list before dispatching.
    NSScrollView* filterScroll = objc_getAssociatedObject(field, kFuiFilterKey);
    if (filterScroll) {
        NSString* q = [[field stringValue] lowercaseString];
        NSMutableArray* all = objc_getAssociatedObject(filterScroll, kFuiAllitemsKey);
        id ds = objc_getAssociatedObject(filterScroll, kFuiDsKey); // FuiListDS defined below
        NSMutableArray* shown = [NSMutableArray array];
        for (NSString* item in all) {
            if ([q length] == 0 ||
                [[item lowercaseString] rangeOfString:q].location != NSNotFound)
                [shown addObject:item];
        }
        [ds setItems:shown];
        [[filterScroll documentView] reloadData];
    }
    int64_t cbId = (int64_t)objc_getAssociatedObject(field, kFuiCbKey);
    if (cbId) fui_dispatch_arg(cbId, 0);
}
@end

static FuiTextDelegate* fuiTextDelegate(void) {
    static FuiTextDelegate* d = nil;
    if (!d) d = [[FuiTextDelegate alloc] init];
    return d;
}

// Read-only multi-line text pane (scrolled). Returns the scroll view;
// fui_set_text/fui_set_font unwrap it via the associated text view.
void* fui_text_view(void* parent) {
    NSTextView* tv = [[NSTextView alloc] init];
    [tv setEditable:NO];
    [tv setSelectable:YES];
    [tv setRichText:NO];
    NSScrollView* sv = [[NSScrollView alloc] init];
    [sv setDocumentView:tv];
    [sv setHasVerticalScroller:YES];
    [sv setBorderType:NSLineBorder];
    objc_setAssociatedObject(sv, kFuiTvKey, tv, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    fui_add_to_parent((NSView*)parent, sv);
    [sv setTranslatesAutoresizingMaskIntoConstraints:NO];
    [[sv.widthAnchor constraintEqualToConstant:480.0] setActive:YES];
    [[sv.heightAnchor constraintEqualToConstant:280.0] setActive:YES];
    return (void*)sv;
}

// Editable multi-line editor (scrolled). Text edits dispatch cbId
// (arg 0); read the content with fui_get_text. Programmatic
// fui_set_text calls are suppressed so handlers cannot loop.
void* fui_text_view_editable(void* parent, int64_t cbId) {
    NSTextView* tv = [[NSTextView alloc] init];
    [tv setEditable:YES];
    [tv setSelectable:YES];
    [tv setRichText:NO];
    [tv setDelegate:fuiTextDelegate()];
    objc_setAssociatedObject(tv, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
    NSScrollView* sv = [[NSScrollView alloc] init];
    [sv setDocumentView:tv];
    [sv setHasVerticalScroller:YES];
    [sv setBorderType:NSLineBorder];
    objc_setAssociatedObject(sv, kFuiTvKey, tv, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    fui_add_to_parent((NSView*)parent, sv);
    [sv setTranslatesAutoresizingMaskIntoConstraints:NO];
    [[sv.widthAnchor constraintEqualToConstant:480.0] setActive:YES];
    [[sv.heightAnchor constraintEqualToConstant:280.0] setActive:YES];
    return (void*)sv;
}

static int64_t gSetTextCount = 0;
int64_t fui_debug_set_text_count(void) { return gSetTextCount; }

void fui_set_text(void* view, const char* text) {
    gSetTextCount++;
    NSString* s = text ? [NSString stringWithUTF8String:text] : @"";
    NSTextView* tv = objc_getAssociatedObject(view, kFuiTvKey);
    if (tv) {
        fuiSuppressTextChange = YES;
        [tv setString:s];
        fuiSuppressTextChange = NO;
    }
    else if ([(id)view isKindOfClass:[NSTextField class]])
        [(NSTextField*)view setStringValue:s];
    else if ([(id)view isKindOfClass:[NSTextView class]]) {
        fuiSuppressTextChange = YES;
        [(NSTextView*)view setString:s];
        fuiSuppressTextChange = NO;
    }
    else if ([(id)view isKindOfClass:[NSButton class]])
        [(NSButton*)view setTitle:s];
}

void fui_set_frame(void* view, double x, double y, double w, double h) {
    [(NSView*)view setFrame:NSMakeRect(x, y, w, h)];
}

void fui_run(void) {
    NSCAssert([NSThread isMainThread], @"Flint UI must run on the main thread");
    NSApplication* app = [NSApplication sharedApplication];
    [app activateIgnoringOtherApps:YES];
    [gWindow makeKeyAndOrderFront:nil];
    // Window is on screen now: effective appearances have settled, so
    // re-resolve card snapshots built before the first layout pass.
    for (NSView* card in gCards) fui_refresh_card(card);
    [app run];
}
void* fui_slider(void* parent, double minV, double maxV, double value, int64_t cbId) {
    NSSlider* s = [[NSSlider alloc] init];
    [s setMinValue:minV];
    [s setMaxValue:maxV];
    [s setDoubleValue:value];
    [s setTarget:fuiSharedTarget()];
    [s setAction:@selector(onClick:)];
    objc_setAssociatedObject(s, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
    fui_add_to_parent((NSView*)parent, s);
    return (void*)s;
}

void* fui_toggle(void* parent, const char* title, int64_t cbId, double initial) {
    NSButton* b = [NSButton buttonWithTitle:
        title ? [NSString stringWithUTF8String:title] : @"Toggle"
        target:fuiSharedTarget() action:@selector(onClick:)];
    [b setButtonType:NSButtonTypePushOnPushOff];
    [b setState:initial != 0 ? NSControlStateValueOn : NSControlStateValueOff];
    objc_setAssociatedObject(b, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
    fui_add_to_parent((NSView*)parent, b);
    return (void*)b;
}

void* fui_progress(void* parent) {
    NSProgressIndicator* p = [[NSProgressIndicator alloc] init];
    [p setStyle:NSProgressIndicatorStyleBar];
    [p setMinValue:0.0];
    [p setMaxValue:1.0];
    [p setDoubleValue:0.0];
    [p setControlSize:NSControlSizeRegular];
    fui_add_to_parent((NSView*)parent, p);
    return (void*)p;
}

const char* fui_get_text(void* view) {
    NSTextView* tv = objc_getAssociatedObject(view, kFuiTvKey);
    if (tv) return [[tv string] UTF8String];
    if ([(id)view isKindOfClass:[NSTextView class]])
        return [[(NSTextView*)view string] UTF8String];
    if ([(id)view isKindOfClass:[NSTextField class]])
        return [(NSTextField*)view stringValue].UTF8String;
    if ([(id)view isKindOfClass:[NSButton class]])
        return [(NSButton*)view title].UTF8String;
    return "";
}

double fui_get_double(void* view) {
    if ([(id)view isKindOfClass:[NSSlider class]])
        return [(NSSlider*)view doubleValue];
    if ([(id)view isKindOfClass:[NSProgressIndicator class]])
        return [(NSProgressIndicator*)view doubleValue];
    if ([(id)view isKindOfClass:[NSButton class]])
        return [(NSButton*)view state] == NSControlStateValueOn ? 1.0 : 0.0;
    return 0.0;
}

void fui_set_double(void* view, double v) {
    if ([(id)view isKindOfClass:[NSSlider class]])
        [(NSSlider*)view setDoubleValue:v];
    else if ([(id)view isKindOfClass:[NSProgressIndicator class]])
        [(NSProgressIndicator*)view setDoubleValue:v];
}


// ---- Phase 4: extra windows, animation, documents, canvas, inspector -----

void* fui_window_new(const char* title, double w, double h) {
    NSString* t = title ? [NSString stringWithUTF8String:title] : @"Flint";
    NSWindow* win = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, w > 0 ? w : 480, h > 0 ? h : 320)
        styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                  NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable)
        backing:NSBackingStoreBuffered defer:NO];
    [win setTitle:t];
    [win center];
    if (gWindow && gWindow != win) {
        // Cascade extra windows so they are not hidden behind the first.
        static int cascade = 0;
        cascade++;
        NSPoint o = [gWindow frame].origin;
        [win setFrameOrigin:NSMakePoint(o.x + 60.0 * cascade, o.y - 60.0 * cascade)];
    }
    [win makeKeyAndOrderFront:nil];
    return (void*)win;
}

void* fui_plain_view(void* parent) {
    NSView* v = [[NSView alloc] init];
    fui_add_to_parent((NSView*)parent, v);
    // A plain view has no intrinsic size; give it a stage size so stacks
    // arrange it at a usable extent (children use manual frames inside).
    [v setTranslatesAutoresizingMaskIntoConstraints:NO];
    [[v.widthAnchor constraintEqualToConstant:400.0] setActive:YES];
    [[v.heightAnchor constraintEqualToConstant:120.0] setActive:YES];
    return (void*)v;
}

void* fui_color_box(void* parent, double r, double g, double b) {
    NSBox* box = [[NSBox alloc] init];
    [box setBoxType:NSBoxCustom];
    [box setBorderWidth:0];
    [box setFillColor:[NSColor colorWithRed:r green:g blue:b alpha:1.0]];
    [box setFrameSize:NSMakeSize(120, 40)];
    fui_add_to_parent((NSView*)parent, box);
    return (void*)box;
}

void fui_animate_frame(void* view, double x, double y, double w, double h, double dur) {
    [NSAnimationContext beginGrouping];
    [[NSAnimationContext currentContext] setDuration:dur];
    [[(NSView*)view animator] setFrame:NSMakeRect(x, y, w, h)];
    [NSAnimationContext endGrouping];
}

const char* fui_open_panel(void) {
    NSOpenPanel* p = [NSOpenPanel openPanel];
    [p setCanChooseFiles:YES];
    [p setCanChooseDirectories:NO];
    [p setAllowsMultipleSelection:NO];
    if ([p runModal] == NSModalResponseOK) {
        NSURL* url = [[p URLs] firstObject];
        if (url) return strdup([[url path] UTF8String]);
    }
    return "";
}

const char* fui_save_panel(const char* suggested) {
    NSSavePanel* p = [NSSavePanel savePanel];
    if (suggested && suggested[0])
        [p setNameFieldStringValue:[NSString stringWithUTF8String:suggested]];
    if ([p runModal] == NSModalResponseOK) {
        NSURL* url = [p URL];
        if (url) return strdup([[url path] UTF8String]);
    }
    return "";
}

static NSString* fui_node_line(NSView* v, int depth) {
    NSMutableString* pad = [NSMutableString string];
    for (int i = 0; i < depth; i++) [pad appendString:@"  "];
    NSString* extra = @"";
    if ([v isKindOfClass:[NSTextField class]])
        extra = [(NSTextField*)v stringValue];
    else if ([v isKindOfClass:[NSButton class]])
        extra = [(NSButton*)v title];
    return [NSString stringWithFormat:@"%@%@ frame=(%.0f,%.0f %.0fx%.0f) hidden=%d %@",
            pad, NSStringFromClass([v class]),
            [v frame].origin.x, [v frame].origin.y,
            [v frame].size.width, [v frame].size.height,
            [v isHidden] ? 1 : 0, extra];
}

static void fui_dump_rec(NSView* v, int depth, NSMutableString* out) {
    NSString* line = fui_node_line(v, depth);
    if (out) [out appendFormat:@"%@\n", line];
    else fprintf(stderr, "%s\n", [line UTF8String]);
    for (NSView* sub in [v subviews]) fui_dump_rec(sub, depth + 1, out);
}

void fui_dump_hierarchy(void* win) {
    NSWindow* w = (NSWindow*)win;
    fprintf(stderr, "window '%s' frame=(%.0f,%.0f %.0fx%.0f)\n",
            [[w title] UTF8String], [w frame].origin.x, [w frame].origin.y,
            [w frame].size.width, [w frame].size.height);
    if ([w contentView]) fui_dump_rec([w contentView], 1, nil);
}

// Same tree as fui_dump_hierarchy, as a string for in-app inspectors.
const char* fui_hierarchy_text(void* win) {
    NSWindow* w = (NSWindow*)win;
    NSMutableString* out = [NSMutableString stringWithFormat:
        @"window '%@' frame=(%.0f,%.0f %.0fx%.0f)\n", [w title],
        [w frame].origin.x, [w frame].origin.y,
        [w frame].size.width, [w frame].size.height];
    if ([w contentView]) fui_dump_rec([w contentView], 1, out);
    return strdup([out UTF8String]);
}


// ---- Polish: typography, surfaces, materials ------------------------------

void fui_set_font(void* view, double size, int64_t weight) {
    NSFontWeight w = NSFontWeightRegular;
    if (weight == 1) w = NSFontWeightMedium;
    else if (weight == 2) w = NSFontWeightSemibold;
    else if (weight == 3) w = NSFontWeightBold;
    NSFont* f = weight == 4
        ? [NSFont monospacedSystemFontOfSize:size weight:NSFontWeightRegular]
        : [NSFont systemFontOfSize:size weight:w];
    NSTextView* tv = objc_getAssociatedObject(view, kFuiTvKey);
    if (tv) {
        [tv setFont:f];
        if ([[tv string] length] > 0)
            [[tv textStorage] addAttribute:NSFontAttributeName value:f
                range:NSMakeRange(0, [[tv string] length])];
    }
    else if ([(id)view isKindOfClass:[NSTextField class]])
        [(NSTextField*)view setFont:f];
    else if ([(id)view isKindOfClass:[NSTextView class]])
        [(NSTextView*)view setFont:f];
    else if ([(id)view isKindOfClass:[NSButton class]])
        [(NSButton*)view setFont:f];
}

// Semantic card surface. CALayer needs a CGColor, which is a one-time
// snapshot: resolve it against the view's EFFECTIVE appearance (not
// the system's) and re-resolve whenever fui_set_appearance runs,
// otherwise a light-mode window keeps a black card (black-on-black).
static void fui_refresh_card(NSView* v) {
    BOOL dark = [[[v effectiveAppearance] name] containsString:@"Dark"];
    NSColor* c = dark
        ? [NSColor colorWithRed:0.16 green:0.16 blue:0.17 alpha:1.0]
        : [NSColor whiteColor];
    [[v layer] setBackgroundColor:[c CGColor]];
}

void fui_set_card(void* view, double radius) {
    NSView* v = (NSView*)view;
    [v setWantsLayer:YES];
    [v layer].cornerRadius = radius;
    [v layer].masksToBounds = YES;
    if (!gCards) gCards = [NSMutableArray array];
    if (![gCards containsObject:v]) [gCards addObject:v];
    fui_refresh_card(v);
}

// Frosted sidebar material behind a container's arranged subviews.
void fui_set_material_sidebar(void* view) {
    NSView* v = (NSView*)view;
    NSVisualEffectView* eff = [[NSVisualEffectView alloc] init];
    [eff setMaterial:NSVisualEffectMaterialSidebar];
    [eff setBlendingMode:NSVisualEffectBlendingModeBehindWindow];
    [eff setState:NSVisualEffectStateActive];
    [eff setTranslatesAutoresizingMaskIntoConstraints:NO];
    [v addSubview:eff positioned:NSWindowBelow relativeTo:nil];
    [NSLayoutConstraint activateConstraints:@[
        [eff.topAnchor constraintEqualToAnchor:v.topAnchor],
        [eff.bottomAnchor constraintEqualToAnchor:v.bottomAnchor],
        [eff.leftAnchor constraintEqualToAnchor:v.leftAnchor],
        [eff.rightAnchor constraintEqualToAnchor:v.rightAnchor],
    ]];
}

// Accent-tinted primary button (system accent color, native bezel).
void fui_set_accent(void* view) {
    if ([(id)view isKindOfClass:[NSButton class]])
        [(NSButton*)view setBezelColor:[NSColor controlAccentColor]];
}

void fui_set_padding(void* view, double inset) {
    NSArray* cons = objc_getAssociatedObject(view, kFuiPadconsKey);
    if (!cons || [cons count] < 4) return;
    [(NSLayoutConstraint*)cons[0] setConstant:inset];       // top
    [(NSLayoutConstraint*)cons[1] setConstant:-inset];      // bottom
    [(NSLayoutConstraint*)cons[2] setConstant:inset];       // left
    [(NSLayoutConstraint*)cons[3] setConstant:-inset];      // right
}
// ---- List (single-column table) -------------------------------------------
// Flint owns the items and the callback; the bridge only holds strings
// and forwards selection changes by integer id (fui_dispatch_arg).
extern void fui_dispatch_arg(int64_t id, int64_t arg);

@interface FuiListDS : NSObject <NSTableViewDataSource, NSTableViewDelegate> {
    NSArray* _items;
    int64_t _cbId;
}
@property (nonatomic, retain) NSArray* items;
@property (nonatomic, assign) int64_t cbId;
@end

@implementation FuiListDS
@synthesize items = _items;
@synthesize cbId = _cbId;
- (NSInteger)numberOfRowsInTableView:(NSTableView*)tv {
    (void)tv;
    return (NSInteger)[_items count];
}
- (id)tableView:(NSTableView*)tv
    objectValueForTableColumn:(NSTableColumn*)col row:(NSInteger)row {
    (void)tv; (void)col;
    return _items[(NSUInteger)row];
}
- (void)tableViewSelectionDidChange:(NSNotification*)n {
    NSTableView* tv = (NSTableView*)[n object];
    fui_dispatch_arg(_cbId, (int64_t)[tv selectedRow]);
}
- (BOOL)tableView:(NSTableView*)tv shouldEditTableColumn:(NSTableColumn*)col row:(NSInteger)row {
    (void)tv; (void)col; (void)row;
    // Cells are read-only unless the app opted in (ui_set_list_editable).
    return objc_getAssociatedObject(self, kFuiEditableKey) ? YES : NO;
}
@end

// Returns the scroll view wrapping the table; the data source rides along
// as an associated object so appends find it later.
void* fui_list_new(void* parent, int64_t cbId) {
    NSTableView* tv = [[NSTableView alloc] init];
    NSTableColumn* col = [[NSTableColumn alloc] initWithIdentifier:@"col"];
    [col setWidth:200.0];
    [tv addTableColumn:col];
    [tv setHeaderView:nil];
    [tv setFocusRingType:NSFocusRingTypeNone];
    FuiListDS* ds = [[FuiListDS alloc] init];
    [ds setItems:[NSArray array]];
    [ds setCbId:cbId];
    [tv setDataSource:ds];
    [tv setDelegate:ds];
    NSScrollView* sv = [[NSScrollView alloc] init];
    [sv setDocumentView:tv];
    [sv setHasVerticalScroller:YES];
    [sv setBorderType:NSNoBorder];
    [sv setFocusRingType:NSFocusRingTypeNone];
    objc_setAssociatedObject(sv, kFuiDsKey, ds, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    fui_add_to_parent((NSView*)parent, sv);
    // Fixed sidebar-friendly width (the scroll view otherwise hugs to a
    // sliver inside the stack).
    [sv setTranslatesAutoresizingMaskIntoConstraints:NO];
    [[sv.widthAnchor constraintEqualToConstant:180.0] setActive:YES];
    return (void*)sv;
}

void fui_list_clear(void* scrollView) {
    FuiListDS* ds = objc_getAssociatedObject(scrollView, kFuiDsKey);
    if (!ds) return;
    [ds setItems:[NSArray array]];
    [[(NSScrollView*)scrollView documentView] reloadData];
}

void fui_list_append(void* scrollView, const char* text) {
    FuiListDS* ds = objc_getAssociatedObject(scrollView, kFuiDsKey);
    if (!ds) return;
    NSMutableArray* next = [NSMutableArray arrayWithArray:[ds items]];
    [next addObject:text ? [NSString stringWithUTF8String:text] : @""];
    [ds setItems:next];
    NSScrollView* sv = (NSScrollView*)scrollView;
    [(NSTableView*)[sv documentView] reloadData];
}

void fui_set_hidden(void* view, int64_t hidden) {
    [(NSView*)view setHidden:hidden != 0];
}

// ---- Customization: enable state, hints, borders, fade, appearance ------

void fui_set_enabled(void* view, int64_t enabled) {
    if ([(id)view respondsToSelector:@selector(setEnabled:)])
        [(id)view setEnabled:enabled != 0];
    else if ([(id)view isKindOfClass:[NSView class]])
        [(NSView*)view setAlphaValue:enabled != 0 ? 1.0 : 0.5];
}

void fui_set_tooltip(void* view, const char* text) {
    [(NSView*)view setToolTip:text ? [NSString stringWithUTF8String:text] : @""];
}

void fui_set_border(void* view, double width, double r, double g, double b) {
    NSView* v = (NSView*)view;
    [v setWantsLayer:YES];
    [v layer].borderWidth = width;
    [v layer].borderColor = [NSColor colorWithRed:r green:g blue:b alpha:1.0].CGColor;
}

void fui_animate_alpha(void* view, double alpha, double dur) {
    [NSAnimationContext beginGrouping];
    [[NSAnimationContext currentContext] setDuration:dur];
    [[(NSView*)view animator] setAlphaValue:alpha];
    [NSAnimationContext endGrouping];
}

// mode: 0 = follow system, 1 = light, 2 = dark.
void fui_set_appearance(void* win, int64_t mode) {
    NSWindow* w = (NSWindow*)win;
    if (!w) return;
    if (mode == 1) [w setAppearance:[NSAppearance appearanceNamed:NSAppearanceNameAqua]];
    else if (mode == 2) [w setAppearance:[NSAppearance appearanceNamed:NSAppearanceNameDarkAqua]];
    else [w setAppearance:nil];
    for (NSView* card in gCards) fui_refresh_card(card);
}

void fui_set_window_min_size(void* win, double w, double h) {
    [(NSWindow*)win setContentMinSize:NSMakeSize(w, h)];
}

void* fui_spacer(void* parent) {
    NSView* v = [[NSView alloc] init];
    [v setContentHuggingPriority:NSLayoutPriorityDefaultLow - 10
        forOrientation:NSLayoutConstraintOrientationHorizontal];
    [v setContentHuggingPriority:NSLayoutPriorityDefaultLow - 10
        forOrientation:NSLayoutConstraintOrientationVertical];
    fui_add_to_parent((NSView*)parent, v);
    return (void*)v;
}

void* fui_divider(void* parent) {
    NSBox* box = [[NSBox alloc] init];
    [box setBoxType:NSBoxSeparator];
    fui_add_to_parent((NSView*)parent, box);
    return (void*)box;
}

void fui_set_size(void* view, double w, double h) {
    NSView* v = (NSView*)view;
    [v setTranslatesAutoresizingMaskIntoConstraints:NO];
    if (w > 0) [[v.widthAnchor constraintEqualToConstant:w] setActive:YES];
    if (h > 0) [[v.heightAnchor constraintEqualToConstant:h] setActive:YES];
}

// style: 0 rounded, 1 plain/link, 2 bordered prominent-like accent.
void fui_set_button_style(void* view, int64_t style) {
    if (![(id)view isKindOfClass:[NSButton class]]) return;
    NSButton* b = (NSButton*)view;
    if (style == 1) {
        [b setBezelStyle:NSBezelStyleInline];
        [b setBordered:NO];
    } else if (style == 2) {
        [b setBezelStyle:NSBezelStyleRounded];
        [b setKeyEquivalent:@"\r"]; // default button
    } else {
        [b setBezelStyle:NSBezelStyleRounded];
        [b setBordered:YES];
    }
}



// ---- Images, icons, rich typography, theming ----------------------------

// NSImage imageWithContentsOfFile: is gone on current macOS; load via
// ImageIO instead (CGImageSource -> CGImage -> NSImage).
static CGImageRef fui_load_cgimage(const char* path) {
    if (!path || !path[0]) return NULL;
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(kCFAllocatorDefault,
        (const UInt8*)path, strlen(path), false);
    if (!url) return NULL;
    CGImageSourceRef src = CGImageSourceCreateWithURL(url, NULL);
    CFRelease(url);
    if (!src) return NULL;
    CGImageRef cg = CGImageSourceCreateImageAtIndex(src, 0, NULL);
    CFRelease(src);
    return cg;
}

static NSImage* fui_load_image(const char* path) {
    CGImageRef cg = fui_load_cgimage(path);
    if (!cg) return nil;
    NSImage* img = [[NSImage alloc] initWithCGImage:cg
        size:NSMakeSize((CGFloat)CGImageGetWidth(cg), (CGFloat)CGImageGetHeight(cg))];
    CGImageRelease(cg);
    return img;
}

void* fui_image_view(void* parent, const char* path) {
    NSImageView* iv = [[FuiImageView alloc] init];
    NSImage* img = path ? fui_load_image(path) : nil;
    if (img) [iv setImage:img];
    [iv setImageScaling:NSImageScaleProportionallyUpOrDown];
    [iv setTranslatesAutoresizingMaskIntoConstraints:NO];
    [[iv.widthAnchor constraintEqualToConstant:320.0] setActive:YES];
    [[iv.heightAnchor constraintEqualToConstant:200.0] setActive:YES];
    fui_add_to_parent((NSView*)parent, iv);
    return (void*)iv;
}

void* fui_image_view_sized(void* parent, const char* path, double w, double h) {
    NSImageView* iv = [[FuiImageView alloc] init];
    NSImage* img = path ? fui_load_image(path) : nil;
    if (img) [iv setImage:img];
    [iv setImageScaling:NSImageScaleProportionallyUpOrDown];
    [iv setTranslatesAutoresizingMaskIntoConstraints:NO];
    if (w > 0) [[iv.widthAnchor constraintEqualToConstant:w] setActive:YES];
    if (h > 0) [[iv.heightAnchor constraintEqualToConstant:h] setActive:YES];
    fui_add_to_parent((NSView*)parent, iv);
    return (void*)iv;
}

void* fui_image_symbol(void* parent, const char* name) {
    NSImageView* iv = [[NSImageView alloc] init];
    NSString* n = name ? [NSString stringWithUTF8String:name] : @"";
    NSImage* img = [NSImage imageWithSystemSymbolName:n accessibilityDescription:nil];
    if (img) [iv setImage:img];
    [iv setImageScaling:NSImageScaleProportionallyUpOrDown];
    [iv setTranslatesAutoresizingMaskIntoConstraints:NO];
    [[iv.widthAnchor constraintEqualToConstant:18.0] setActive:YES];
    [[iv.heightAnchor constraintEqualToConstant:18.0] setActive:YES];
    fui_add_to_parent((NSView*)parent, iv);
    return (void*)iv;
}

void fui_set_image(void* view, const char* path) {
    NSImage* img = path ? fui_load_image(path) : nil;
    if (!img) return;
    if ([(id)view isKindOfClass:[NSImageView class]])
        [(NSImageView*)view setImage:img];
    else if ([(id)view isKindOfClass:[NSButton class]])
        [(NSButton*)view setImage:img];
}

void fui_set_image_symbol(void* view, const char* name) {
    NSString* n = name ? [NSString stringWithUTF8String:name] : @"";
    NSImage* img = [NSImage imageWithSystemSymbolName:n accessibilityDescription:nil];
    if (!img) return;
    if ([(id)view isKindOfClass:[NSImageView class]])
        [(NSImageView*)view setImage:img];
    else if ([(id)view isKindOfClass:[NSButton class]]) {
        [(NSButton*)view setImage:img];
        if ([[(NSButton*)view title] length] > 0)
            [(NSButton*)view setImagePosition:NSImageLeft];
    }
}

// Full-bleed photo/art backdrop on any view (hero sections, headers).
void fui_set_background_image(void* view, const char* path) {
    NSView* v = (NSView*)view;
    NSImage* img = path ? fui_load_image(path) : nil;
    if (!img) return;
    [v setWantsLayer:YES];
    (void)img;
    CGImageRef cg = fui_load_cgimage(path);
    if (!cg) return;
    [[v layer] setContents:(__bridge id)cg];
    CGImageRelease(cg);
    [[v layer] setContentsGravity:kCAGravityResizeAspectFill];
}

void fui_set_background(void* view, double r, double g, double b, double alpha) {
    NSView* v = (NSView*)view;
    [v setWantsLayer:YES];
    [[v layer] setBackgroundColor:
        [NSColor colorWithRed:r green:g blue:b alpha:alpha].CGColor];
}

void fui_set_corner(void* view, double radius) {
    NSView* v = (NSView*)view;
    [v setWantsLayer:YES];
    [[v layer] setCornerRadius:radius];
    [[v layer] setMasksToBounds:YES];
    // Layer-enabling snapshots an NSImageView's contents at that
    // moment; offscreen (detached tab) that snapshot is empty, so
    // re-assign the image to repopulate the layer backing store.
    if ([v isKindOfClass:[NSImageView class]]) {
        NSImage* img = [(NSImageView*)v image];
        if (img) [(NSImageView*)v setImage:img];
    }
    [v setNeedsDisplay:YES];
    [[v layer] setNeedsDisplay];
}

void fui_set_shadow(void* view, double opacity, double radius, double dy) {
    NSView* v = (NSView*)view;
    [v setWantsLayer:YES];
    [[v layer] setShadowOpacity:opacity];
    [[v layer] setShadowRadius:radius];
    [[v layer] setShadowOffset:NSMakeSize(0, dy)];
    [[v layer] setShadowColor:[[NSColor blackColor] CGColor]];
    [[v layer] setMasksToBounds:NO];
}

void fui_set_text_color(void* view, double r, double g, double b) {
    NSColor* c = [NSColor colorWithRed:r green:g blue:b alpha:1.0];
    NSTextView* tv = objc_getAssociatedObject(view, kFuiTvKey);
    if (tv) {
        [tv setTextColor:c];
        if ([[tv string] length] > 0)
            [[tv textStorage] addAttribute:NSForegroundColorAttributeName value:c
                range:NSMakeRange(0, [[tv string] length])];
    } else if ([(id)view isKindOfClass:[NSTextField class]]) {
        [(NSTextField*)view setTextColor:c];
    } else if ([(id)view isKindOfClass:[NSButton class]]) {
        NSButton* btn = (NSButton*)view;
        NSMutableAttributedString* s = [[NSMutableAttributedString alloc]
            initWithString:[btn title]];
        [s addAttribute:NSForegroundColorAttributeName value:c
            range:NSMakeRange(0, [s length])];
        if ([btn font])
            [s addAttribute:NSFontAttributeName value:[btn font]
                range:NSMakeRange(0, [s length])];
        [btn setAttributedTitle:s];
    }
}

// align: 0 left, 1 center, 2 right, 3 justified.
void fui_set_alignment(void* view, int64_t align) {
    // Documented: 0 left, 1 center, 2 right, 3 justified.
    // NSTextAlignment raw values differ (center is 2), so map.
    NSTextAlignment a = NSTextAlignmentLeft;
    if (align == 1) a = NSTextAlignmentCenter;
    else if (align == 2) a = NSTextAlignmentRight;
    else if (align == 3) a = NSTextAlignmentJustified;
    if ([(id)view isKindOfClass:[NSTextField class]])
        [(NSTextField*)view setAlignment:a];
    else if ([(id)view isKindOfClass:[NSTextView class]])
        [(NSTextView*)view setAlignment:a];
    else if ([(id)view isKindOfClass:[NSButton class]])
        [(NSButton*)view setAlignment:a];
}

void fui_set_font_name(void* view, const char* name, double size) {
    NSString* n = name ? [NSString stringWithUTF8String:name] : @"";
    NSFont* f = [NSFont fontWithName:n size:size];
    if (!f) f = [NSFont systemFontOfSize:size];
    NSTextView* tv = objc_getAssociatedObject(view, kFuiTvKey);
    if (tv) {
        [tv setFont:f];
        if ([[tv string] length] > 0)
            [[tv textStorage] addAttribute:NSFontAttributeName value:f
                range:NSMakeRange(0, [[tv string] length])];
    } else if ([(id)view isKindOfClass:[NSTextField class]]) {
        [(NSTextField*)view setFont:f];
    } else if ([(id)view isKindOfClass:[NSButton class]]) {
        [(NSButton*)view setFont:f];
    }
}

// Letter-spacing for display type. Applies to the label's current
// text, so set the text first (or re-apply after ui_set_text).
void fui_set_tracking(void* view, double pts) {
    if (![(id)view isKindOfClass:[NSTextField class]]) return;
    NSTextField* t = (NSTextField*)view;
    NSDictionary* attrs = @{NSKernAttributeName: @(pts)};
    NSAttributedString* s = [[NSAttributedString alloc]
        initWithString:[t stringValue] attributes:attrs];
    if ([t font]) {
        NSMutableAttributedString* ms = [s mutableCopy];
        [ms addAttribute:NSFontAttributeName value:[t font]
            range:NSMakeRange(0, [ms length])];
        if ([t textColor])
            [ms addAttribute:NSForegroundColorAttributeName value:[t textColor]
                range:NSMakeRange(0, [ms length])];
        s = ms;
    }
    [t setAttributedStringValue:s];
}


// ---- Split view, menus/shortcuts, web view (production layout) ---------

void* fui_split_view(void* parent, int64_t vertical) {
    NSSplitView* s = [[NSSplitView alloc] init];
    [s setVertical:vertical != 0];
    [s setDividerStyle:NSSplitViewDividerStylePaneSplitter];
    fui_add_to_parent((NSView*)parent, s);
    return (void*)s;
}

void fui_set_split_position(void* split, double pos) {
    NSSplitView* s = (NSSplitView*)split;
    if ([s subviews].count > 1) [s setPosition:pos ofDividerAtIndex:0];
    // At build time the split still has its placeholder frame, so the
    // position clamps/drifts; re-apply next run-loop turn when the
    // real pane size is known (same pattern as async tab select).
    dispatch_async(dispatch_get_main_queue(), ^{
        if ([s subviews].count > 1) [s setPosition:pos ofDividerAtIndex:0];
    });
}

void* fui_menu_new(const char* title) {
    return (void*)[[NSMenu alloc] initWithTitle:
        title ? [NSString stringWithUTF8String:title] : @"Menu"];
}

void fui_add_menu(void* menu) {
    if (!gMainMenu) return;
    NSMenuItem* item = [[NSMenuItem alloc] init];
    [item setSubmenu:(NSMenu*)menu];
    [gMainMenu addItem:item];
}

void fui_menu_item(void* menu, const char* title, const char* key,
                   int64_t modifiers, int64_t cbId, int64_t arg) {
    NSMenuItem* it = [[NSMenuItem alloc] initWithTitle:
        title ? [NSString stringWithUTF8String:title] : @"Item"
        action:@selector(onClick:)
        keyEquivalent:key ? [NSString stringWithUTF8String:key] : @""];
    [it setTarget:fuiSharedTarget()];
    if (modifiers != 0)
        [it setKeyEquivalentModifierMask:(NSEventModifierFlags)modifiers];
    objc_setAssociatedObject(it, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
    objc_setAssociatedObject(it, kFuiArgKey, (id)(uintptr_t)arg, OBJC_ASSOCIATION_ASSIGN);
    [(NSMenu*)menu addItem:it];
}

void fui_menu_separator(void* menu) {
    [(NSMenu*)menu addItem:[NSMenuItem separatorItem]];
}

void* fui_web_view(void* parent) {
    WKWebView* wv = [[WKWebView alloc] initWithFrame:NSMakeRect(0, 0, 400, 300)];
    fui_add_to_parent((NSView*)parent, wv);
    // Fill the pane: pin to the parent edges instead of a fixed size,
    // and let the stack stretch it by removing hug resistance.
    [wv setTranslatesAutoresizingMaskIntoConstraints:NO];
    [wv setContentHuggingPriority:NSLayoutPriorityDefaultLow - 1
        forOrientation:NSLayoutConstraintOrientationHorizontal];
    [wv setContentHuggingPriority:NSLayoutPriorityDefaultLow - 1
        forOrientation:NSLayoutConstraintOrientationVertical];
    [[wv.widthAnchor constraintEqualToAnchor:[(NSView*)parent widthAnchor]] setActive:YES];
    [[wv.heightAnchor constraintEqualToAnchor:[(NSView*)parent heightAnchor]] setActive:YES];
    return (void*)wv;
}

void fui_web_load_html(void* view, const char* html) {
    NSString* h = html ? [NSString stringWithUTF8String:html] : @"";
    [(WKWebView*)view loadHTMLString:h baseURL:nil];
}

void fui_web_load_url(void* view, const char* url) {
    NSString* s = url ? [NSString stringWithUTF8String:url] : @"";
    NSURL* u = [NSURL URLWithString:s];
    if (u) [(WKWebView*)view loadRequest:[NSURLRequest requestWithURL:u]];
}

void fui_web_reload(void* view) {
    [(WKWebView*)view reload];
}

// Dispatch a key equivalent through the main menu exactly as
// NSApplication sendEvent does for a real key press: AppKit matches
// the item, fires its action, and reports whether it handled the key.
// Returns 1 when a menu item consumed the shortcut, else 0.
int64_t fui_perform_key(const char* key, int64_t modifiers) {
    NSString* k = key ? [NSString stringWithUTF8String:key] : @"";
    NSEvent* ev = [NSEvent keyEventWithType:NSEventTypeKeyDown
        location:NSZeroPoint
        modifierFlags:(NSEventModifierFlags)modifiers
        timestamp:0
        windowNumber:0
        context:nil
        characters:k
        charactersIgnoringModifiers:k
        isARepeat:NO
        keyCode:0];
    BOOL handled = [[NSApp mainMenu] performKeyEquivalent:ev];
    return handled ? 1 : 0;
}

void* fui_draggable(void* parent, const char* text, int64_t dropCbId, int64_t dragEndCbId) {
    FuiDragView* v = [[FuiDragView alloc] initWithFrame:NSMakeRect(0, 0, 170, 44)];
    [v registerForDraggedTypes:@[NSPasteboardTypeString]];
    objc_setAssociatedObject(v, kFuiDragtextKey,
        text ? [NSString stringWithUTF8String:text] : @"",
        OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    objc_setAssociatedObject(v, kFuiCbKey, (id)(uintptr_t)dropCbId, OBJC_ASSOCIATION_ASSIGN);
    objc_setAssociatedObject(v, kFuiDragendcbKey, (id)(uintptr_t)dragEndCbId, OBJC_ASSOCIATION_ASSIGN);
    NSString* label = text ? [NSString stringWithUTF8String:text] : @"";
    NSTextField* t = [NSTextField labelWithString:label];
    [t setAlignment:NSTextAlignmentCenter];
    [t setTranslatesAutoresizingMaskIntoConstraints:NO];
    [v addSubview:t];
    [NSLayoutConstraint activateConstraints:@[
        [[t centerXAnchor] constraintEqualToAnchor:[v centerXAnchor]],
        [[t centerYAnchor] constraintEqualToAnchor:[v centerYAnchor]],
    ]];
    fui_add_to_parent((NSView*)parent, v);
    return (void*)v;
}

const char* fui_drop_get(void* view) {
    NSString* s = objc_getAssociatedObject(view, kFuiDroppedKey);
    return s ? [s UTF8String] : "";
}

static CAMediaTimingFunction* fui_timing(int64_t curve) {
    if (curve == 1) return [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseIn];
    if (curve == 2) return [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseOut];
    if (curve == 3) return [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
    return [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionLinear];
}

void fui_animate_frame_curve(void* view, double x, double y, double w, double h, double dur, int64_t curve) {
    [NSAnimationContext beginGrouping];
    [[NSAnimationContext currentContext] setDuration:dur];
    [[NSAnimationContext currentContext] setTimingFunction:fui_timing(curve)];
    [[(NSView*)view animator] setFrame:NSMakeRect(x, y, w, h)];
    [NSAnimationContext endGrouping];
}

void fui_animate_alpha_curve(void* view, double alpha, double dur, int64_t curve) {
    [NSAnimationContext beginGrouping];
    [[NSAnimationContext currentContext] setDuration:dur];
    [[NSAnimationContext currentContext] setTimingFunction:fui_timing(curve)];
    [[(NSView*)view animator] setAlphaValue:alpha];
    [NSAnimationContext endGrouping];
}


// ---- Date picker + combo box --------------------------------------------

void* fui_date_picker_new(void* parent, int64_t cbId) {
    NSDatePicker* p = [[NSDatePicker alloc] init];
    [p setDatePickerElements:NSDatePickerElementFlagYearMonthDay | NSDatePickerElementFlagHourMinuteSecond];
    [p setTarget:fuiSharedTarget()];
    [p setAction:@selector(onClick:)];
    objc_setAssociatedObject(p, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
    fui_add_to_parent((NSView*)parent, p);
    [p setTranslatesAutoresizingMaskIntoConstraints:NO];
    [[p.widthAnchor constraintEqualToConstant:300.0] setActive:YES];
    [[p.heightAnchor constraintEqualToConstant:28.0] setActive:YES];
    return (void*)p;
}

// Seconds since the Unix epoch.
int64_t fui_date_get(void* picker) {
    return (int64_t)[[(NSDatePicker*)picker dateValue] timeIntervalSince1970];
}

void fui_date_set(void* picker, int64_t seconds) {
    [(NSDatePicker*)picker setDateValue:
        [NSDate dateWithTimeIntervalSince1970:(NSTimeInterval)seconds]];
}

void* fui_combo_new(void* parent, int64_t cbId) {
    NSComboBox* c = [[NSComboBox alloc] init];
    [c setCompletes:YES];
    [c setTarget:fuiSharedTarget()];
    [c setAction:@selector(onClick:)];
    objc_setAssociatedObject(c, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
    fui_add_to_parent((NSView*)parent, c);
    [c setTranslatesAutoresizingMaskIntoConstraints:NO];
    [[c.widthAnchor constraintEqualToConstant:220.0] setActive:YES];
    [[c.heightAnchor constraintEqualToConstant:28.0] setActive:YES];
    return (void*)c;
}

void fui_combo_add(void* combo, const char* label) {
    [(NSComboBox*)combo addItemWithObjectValue:
        label ? [NSString stringWithUTF8String:label] : @""];
}

const char* fui_combo_get(void* combo) {
    NSComboBox* c = (NSComboBox*)combo;
    id v = [c objectValueOfSelectedItem];
    if (v) return [v UTF8String];
    return [[c stringValue] UTF8String];
}

void fui_combo_set(void* combo, const char* text) {
    [(NSComboBox*)combo setStringValue:
        text ? [NSString stringWithUTF8String:text] : @""];
}


// ---- Popup button, alerts, secure field, color well, context menus -----

void* fui_popup_new(void* parent, int64_t cbId) {
    NSPopUpButton* p = [[NSPopUpButton alloc] init];
    [p setPullsDown:NO];
    [p setTarget:fuiSharedTarget()];
    [p setAction:@selector(onClick:)];
    objc_setAssociatedObject(p, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
    fui_add_to_parent((NSView*)parent, p);
    [p setTranslatesAutoresizingMaskIntoConstraints:NO];
    [[p.widthAnchor constraintEqualToConstant:190.0] setActive:YES];
    [[p.heightAnchor constraintEqualToConstant:28.0] setActive:YES];
    return (void*)p;
}

void fui_popup_add(void* popup, const char* label) {
    [(NSPopUpButton*)popup addItemWithTitle:
        label ? [NSString stringWithUTF8String:label] : @""];
}

int64_t fui_popup_get(void* popup) {
    return (int64_t)[(NSPopUpButton*)popup indexOfSelectedItem];
}

void fui_popup_select(void* popup, int64_t idx) {
    [(NSPopUpButton*)popup selectItemAtIndex:(NSInteger)idx];
}

void* fui_alert_new(const char* title, const char* message) {
    NSAlert* a = [[NSAlert alloc] init];
    [a setMessageText:title ? [NSString stringWithUTF8String:title] : @""];
    [a setInformativeText:message ? [NSString stringWithUTF8String:message] : @""];
    [a setAlertStyle:NSAlertStyleInformational];
    return (void*)a;
}

void fui_alert_add_button(void* alert, const char* label) {
    [(NSAlert*)alert addButtonWithTitle:
        label ? [NSString stringWithUTF8String:label] : @"OK"];
}

// Blocks modally. Returns the zero-based button index.
int64_t fui_alert_run(void* alert) {
    NSInteger r = [(NSAlert*)alert runModal];
    return (int64_t)(r - NSAlertFirstButtonReturn);
}

void* fui_textfield_secure(void* parent, const char* placeholder) {
    NSSecureTextField* t = [[NSSecureTextField alloc] init];
    [t setPlaceholderString:
        placeholder ? [NSString stringWithUTF8String:placeholder] : @""];
    fui_add_to_parent((NSView*)parent, t);
    return (void*)t;
}

void* fui_color_well(void* parent, double r, double g, double b, int64_t cbId) {
    NSColorWell* w = [[NSColorWell alloc] init];
    [w setColor:[NSColor colorWithRed:r green:g blue:b alpha:1.0]];
    [w setTarget:fuiSharedTarget()];
    [w setAction:@selector(onClick:)];
    objc_setAssociatedObject(w, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
    fui_add_to_parent((NSView*)parent, w);
    [w setTranslatesAutoresizingMaskIntoConstraints:NO];
    [[w.widthAnchor constraintEqualToConstant:52.0] setActive:YES];
    [[w.heightAnchor constraintEqualToConstant:28.0] setActive:YES];
    return (void*)w;
}

// Packed 0xRRGGBB of the well color (sRGB).
int64_t fui_get_color(void* view) {
    if (![(id)view isKindOfClass:[NSColorWell class]]) return 0;
    NSColor* c = [[(NSColorWell*)view color]
        colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
    CGFloat r = 0, g = 0, b = 0, a = 1;
    [c getRed:&r green:&g blue:&b alpha:&a];
    return (int64_t)(((int)(r * 255.0)) << 16) |
           (int64_t)(((int)(g * 255.0)) << 8) | (int64_t)((int)(b * 255.0));
}

void fui_set_view_menu(void* view, void* menu) {
    [(NSView*)view setMenu:(NSMenu*)menu];
}


// ---- Segmented control --------------------------------------------------

void* fui_segmented_new(void* parent, int64_t cbId) {
    NSSegmentedControl* seg = [[NSSegmentedControl alloc] init];
    [seg setSegmentCount:0];
    [seg setTarget:fuiSharedTarget()];
    [seg setAction:@selector(onClick:)];
    objc_setAssociatedObject(seg, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
    fui_add_to_parent((NSView*)parent, seg);
    return (void*)seg;
}

void fui_segmented_add(void* seg, const char* label) {
    NSSegmentedControl* s = (NSSegmentedControl*)seg;
    NSInteger n = [s segmentCount];
    [s setSegmentCount:n + 1];
    [s setLabel:label ? [NSString stringWithUTF8String:label] : @""
        forSegment:n];
}

int64_t fui_segmented_get(void* seg) {
    return (int64_t)[(NSSegmentedControl*)seg selectedSegment];
}

void fui_segmented_select(void* seg, int64_t idx) {
    [(NSSegmentedControl*)seg setSelectedSegment:(NSInteger)idx];
}

// ---- Searchable list ----------------------------------------------------

void* fui_search_list_new(void* parent, const char* placeholder, int64_t cbId) {
    NSStackView* stack = [[NSStackView alloc] init];
    [stack setOrientation:NSUserInterfaceLayoutOrientationVertical];
    [stack setSpacing:8.0];
    [stack setAlignment:NSLayoutAttributeCenterX];
    NSSearchField* sf = [[NSSearchField alloc] init];
    [sf setPlaceholderString:
        placeholder ? [NSString stringWithUTF8String:placeholder] : @"Search"];
    [sf setDelegate:fuiTextDelegate()];
    objc_setAssociatedObject(sf, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
    [sf setTranslatesAutoresizingMaskIntoConstraints:NO];
    [[sf.widthAnchor constraintEqualToConstant:320.0] setActive:YES];
    // List identical to fui_list_new, but owned by this stack.
    NSTableView* tv = [[NSTableView alloc] init];
    NSTableColumn* col = [[NSTableColumn alloc] initWithIdentifier:@"col"];
    [col setWidth:300.0];
    [tv addTableColumn:col];
    [tv setHeaderView:nil];
    [tv setFocusRingType:NSFocusRingTypeNone];
    FuiListDS* ds = [[FuiListDS alloc] init];
    [ds setItems:[NSArray array]];
    [ds setCbId:cbId];
    [tv setDataSource:ds];
    [tv setDelegate:ds];
    NSScrollView* sv = [[NSScrollView alloc] init];
    [sv setDocumentView:tv];
    [sv setHasVerticalScroller:YES];
    [sv setBorderType:NSNoBorder];
    [sv setFocusRingType:NSFocusRingTypeNone];
    objc_setAssociatedObject(sv, kFuiDsKey, ds, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    objc_setAssociatedObject(sv, kFuiAllitemsKey,
        [NSMutableArray array], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    objc_setAssociatedObject(sf, kFuiFilterKey, sv, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    [sv setTranslatesAutoresizingMaskIntoConstraints:NO];
    [[sv.widthAnchor constraintEqualToConstant:320.0] setActive:YES];
    [[sv.heightAnchor constraintEqualToConstant:220.0] setActive:YES];
    [stack addArrangedSubview:sf];
    [stack addArrangedSubview:sv];
    objc_setAssociatedObject(stack, kFuiFieldKey, sf, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    objc_setAssociatedObject(stack, kFuiSvKey, sv, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    fui_add_to_parent((NSView*)parent, stack);
    return (void*)stack;
}

void* fui_search_field(void* stack) {
    return objc_getAssociatedObject(stack, kFuiFieldKey);
}

void fui_search_list_add(void* stack, const char* text) {
    NSScrollView* sv = objc_getAssociatedObject(stack, kFuiSvKey);
    if (!sv) return;
    NSMutableArray* all = objc_getAssociatedObject(sv, kFuiAllitemsKey);
    [all addObject:text ? [NSString stringWithUTF8String:text] : @""];
    id ds = objc_getAssociatedObject(sv, kFuiDsKey);
    [ds setItems:[NSArray arrayWithArray:all]];
    [[sv documentView] reloadData];
}

// Re-apply the current search text as the filter (e.g. after a
// programmatic ui_set_text on the search field).
void fui_search_apply(void* stack) {
    NSScrollView* sv = objc_getAssociatedObject(stack, kFuiSvKey);
    NSSearchField* sf = objc_getAssociatedObject(stack, kFuiFieldKey);
    if (!sv || !sf) return;
    NSString* q = [[sf stringValue] lowercaseString];
    NSMutableArray* all = objc_getAssociatedObject(sv, kFuiAllitemsKey);
    FuiListDS* ds = objc_getAssociatedObject(sv, kFuiDsKey);
    NSMutableArray* shown = [NSMutableArray array];
    for (NSString* item in all) {
        if ([q length] == 0 ||
            [[item lowercaseString] rangeOfString:q].location != NSNotFound)
            [shown addObject:item];
    }
    [ds setItems:shown];
    [[sv documentView] reloadData];
}


// ---- Grid / collection view ---------------------------------------------

@interface FuiGridItem : NSCollectionViewItem {
    NSImageView* _icon;
    NSTextField* _label;
}
- (void)configureIcon:(NSImage*)img title:(NSString*)t;
@end

@implementation FuiGridItem
- (void)loadView {
    NSView* root = [[NSView alloc] init];
    [root setWantsLayer:YES];
    _icon = [[FuiImageView alloc] init];
    [_icon setImageScaling:NSImageScaleProportionallyUpOrDown];
    [_icon setTranslatesAutoresizingMaskIntoConstraints:NO];
    _label = [NSTextField labelWithString:@""];
    [_label setAlignment:NSTextAlignmentCenter];
    [_label setFont:[NSFont systemFontOfSize:12.0]];
    [_label setTranslatesAutoresizingMaskIntoConstraints:NO];
    [root addSubview:_icon];
    [root addSubview:_label];
    [NSLayoutConstraint activateConstraints:@[
        [[_icon topAnchor] constraintEqualToAnchor:[root topAnchor] constant:12.0],
        [[_icon centerXAnchor] constraintEqualToAnchor:[root centerXAnchor]],
        [[_icon widthAnchor] constraintEqualToConstant:64.0],
        [[_icon heightAnchor] constraintEqualToConstant:64.0],
        [[_label topAnchor] constraintEqualToAnchor:[_icon bottomAnchor] constant:8.0],
        [[_label centerXAnchor] constraintEqualToAnchor:[root centerXAnchor]],
        [[_label leadingAnchor] constraintGreaterThanOrEqualToAnchor:[root leadingAnchor] constant:4.0],
        [[_label trailingAnchor] constraintLessThanOrEqualToAnchor:[root trailingAnchor] constant:-4.0],
    ]];
    [self setView:root];
}
- (void)configureIcon:(NSImage*)img title:(NSString*)t {
    [_icon setImage:img];
    [_label setStringValue:t ? t : @""];
}
- (void)setSelected:(BOOL)sel {
    [super setSelected:sel];
    NSView* root = [self view];
    if (!root || ![root layer]) return;
    if (sel) {
        [[root layer] setBackgroundColor:
            [[NSColor controlAccentColor] colorWithAlphaComponent:0.85].CGColor];
        [[root layer] setCornerRadius:10.0];
        [_label setTextColor:[NSColor whiteColor]];
    } else {
        [[root layer] setBackgroundColor:[[NSColor clearColor] CGColor]];
        [_label setTextColor:[NSColor labelColor]];
    }
}
@end

@interface FuiGridDS : NSObject <NSCollectionViewDataSource, NSCollectionViewDelegate> {
    NSMutableArray* _icons;
    NSMutableArray* _titles;
    int64_t _cbId;
}
@property (nonatomic, retain) NSMutableArray* icons;
@property (nonatomic, retain) NSMutableArray* titles;
@property (nonatomic, assign) int64_t cbId;
@end

@implementation FuiGridDS
@synthesize icons = _icons;
@synthesize titles = _titles;
@synthesize cbId = _cbId;
- (NSInteger)collectionView:(NSCollectionView*)cv numberOfItemsInSection:(NSInteger)section {
    (void)cv; (void)section;
    return (NSInteger)[_titles count];
}
- (NSCollectionViewItem*)collectionView:(NSCollectionView*)cv
    itemForRepresentedObjectAtIndexPath:(NSIndexPath*)ip {
    FuiGridItem* item = (FuiGridItem*)[cv makeItemWithIdentifier:@"cell" forIndexPath:ip];
    NSString* icon = _icons[(NSUInteger)ip.item];
    NSImage* img = nil;
    if ([icon hasPrefix:@"symbol:"]) {
        img = [NSImage imageWithSystemSymbolName:
            [icon substringFromIndex:7] accessibilityDescription:nil];
    } else {
        img = fui_load_image([icon UTF8String]);
    }
    [item configureIcon:img title:_titles[(NSUInteger)ip.item]];
    return item;
}
- (void)collectionView:(NSCollectionView*)cv didSelectItemsAtIndexPaths:(NSSet*)paths {
    (void)cv;
    NSIndexPath* ip = [paths anyObject];
    if (ip) fui_dispatch_arg(_cbId, (int64_t)ip.item);
}
@end

void* fui_grid_new(void* parent, int64_t cbId) {
    NSCollectionViewFlowLayout* layout = [[NSCollectionViewFlowLayout alloc] init];
    [layout setItemSize:NSMakeSize(120.0, 120.0)];
    [layout setMinimumInteritemSpacing:16.0];
    [layout setMinimumLineSpacing:16.0];
    [layout setSectionInset:NSEdgeInsetsMake(16.0, 16.0, 16.0, 16.0)];
    NSCollectionView* cv = [[NSCollectionView alloc] init];
    [cv setCollectionViewLayout:layout];
    [cv setBackgroundColors:@[]];
    [cv registerClass:[FuiGridItem class] forItemWithIdentifier:@"cell"];
    FuiGridDS* ds = [[FuiGridDS alloc] init];
    [ds setIcons:[NSMutableArray array]];
    [ds setTitles:[NSMutableArray array]];
    [ds setCbId:cbId];
    [cv setDataSource:ds];
    [cv setDelegate:ds];
    NSScrollView* sv = [[NSScrollView alloc] init];
    [sv setDocumentView:cv];
    [sv setHasVerticalScroller:YES];
    [sv setBorderType:NSNoBorder];
    [sv setDrawsBackground:NO];
    [sv setFocusRingType:NSFocusRingTypeNone];
    [cv setFocusRingType:NSFocusRingTypeNone];
    objc_setAssociatedObject(sv, kFuiGdsKey, ds, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    fui_add_to_parent((NSView*)parent, sv);
    [sv setTranslatesAutoresizingMaskIntoConstraints:NO];
    [[sv.widthAnchor constraintEqualToConstant:560.0] setActive:YES];
    [[sv.heightAnchor constraintEqualToConstant:300.0] setActive:YES];
    return (void*)sv;
}

// icon: "symbol:<name>" for SF Symbols, otherwise a file path.
void fui_grid_add_item(void* scrollView, const char* icon, const char* title) {
    FuiGridDS* ds = objc_getAssociatedObject(scrollView, kFuiGdsKey);
    if (!ds) return;
    [[ds icons] addObject:icon ? [NSString stringWithUTF8String:icon] : @""];
    [[ds titles] addObject:title ? [NSString stringWithUTF8String:title] : @""];
    [[(NSScrollView*)scrollView documentView] reloadData];
}

void fui_grid_clear(void* scrollView) {
    FuiGridDS* ds = objc_getAssociatedObject(scrollView, kFuiGdsKey);
    if (!ds) return;
    [[ds icons] removeAllObjects];
    [[ds titles] removeAllObjects];
    [[(NSScrollView*)scrollView documentView] reloadData];
}


// ---- Stack fill/stretch layout ------------------------------------------

void fui_set_stack_distribution(void* stack, int64_t mode) {
    if ([(id)stack isKindOfClass:[NSStackView class]])
        [(NSStackView*)stack setDistribution:(NSStackViewDistribution)mode];
}

// align: 0 leading/top, 1 center (default), 2 trailing/bottom, 3 fill.
// Cross-axis fill via an explicit size constraint (AppKit rejects
// Width/Height stack alignment, so pin it ourselves).
static void fui_apply_cross_fill(NSStackView* s, NSView* child) {
    BOOL vert = [s orientation] == NSUserInterfaceLayoutOrientationVertical;
    [child setContentHuggingPriority:250
        forOrientation:vert ? NSLayoutConstraintOrientationHorizontal
                            : NSLayoutConstraintOrientationVertical];
    [child setTranslatesAutoresizingMaskIntoConstraints:NO];
    NSLayoutConstraint* c = vert
        ? [child.widthAnchor constraintEqualToAnchor:[s widthAnchor]]
        : [child.heightAnchor constraintEqualToAnchor:[s heightAnchor]];
    [c setActive:YES];
}

void fui_set_stack_alignment(void* stack, int64_t align) {
    if (![(id)stack isKindOfClass:[NSStackView class]]) return;
    NSStackView* s = (NSStackView*)stack;
    BOOL vert = [s orientation] == NSUserInterfaceLayoutOrientationVertical;
    NSLayoutAttribute a;
    if (align == 0) a = vert ? NSLayoutAttributeLeft : NSLayoutAttributeTop;
    else if (align == 2) a = vert ? NSLayoutAttributeRight : NSLayoutAttributeBottom;
    else if (align == 3) a = vert ? NSLayoutAttributeWidth : NSLayoutAttributeHeight;
    else a = vert ? NSLayoutAttributeCenterX : NSLayoutAttributeCenterY;
    [s setAlignment:a];
    // AppKit silently rejects Width/Height (fill) alignment on an
    // empty stack; fui_add_to_parent re-applies it once views arrive.
    // Fill also needs arranged views to surrender their required
    // cross-axis hugging, or intrinsic sizes win over the fill size.
    objc_setAssociatedObject(s, kFuiStackalignKey, @(align), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (align == 3) {
        for (NSView* child in [s arrangedSubviews])
            fui_apply_cross_fill(s, child);
    }
}

// Low hugging/compression priority: in a Fill-distribution stack this
// view absorbs extra space and stretches when the window resizes.
void fui_set_stretch(void* view) {
    NSView* v = (NSView*)view;
    [v setContentHuggingPriority:250
        forOrientation:NSLayoutConstraintOrientationHorizontal];
    [v setContentHuggingPriority:250
        forOrientation:NSLayoutConstraintOrientationVertical];
    [v setContentCompressionResistancePriority:250
        forOrientation:NSLayoutConstraintOrientationHorizontal];
    [v setContentCompressionResistancePriority:250
        forOrientation:NSLayoutConstraintOrientationVertical];
}

void fui_set_hug(void* view) {
    NSView* v = (NSView*)view;
    [v setContentHuggingPriority:NSLayoutPriorityRequired
        forOrientation:NSLayoutConstraintOrientationHorizontal];
    [v setContentHuggingPriority:NSLayoutPriorityRequired
        forOrientation:NSLayoutConstraintOrientationVertical];
}

// Transparent list/table background so rows sit directly on the
// surrounding card/material instead of an inset dark rectangle.
void fui_set_list_bg(void* scroll) {
    NSScrollView* sv = (NSScrollView*)scroll;
    [sv setDrawsBackground:NO];
    id doc = [sv documentView];
    if ([doc isKindOfClass:[NSTableView class]])
        [(NSTableView*)doc setBackgroundColor:[NSColor clearColor]];
    if ([doc isKindOfClass:[NSCollectionView class]] &&
        [doc respondsToSelector:@selector(setDrawsBackground:)])
        [(NSCollectionView*)doc setDrawsBackground:NO];
}

// Wire a text field so pressing Enter (or ending editing) fires cbId.
void fui_set_field_action(void* view, int64_t cbId) {
    if ([(id)view isKindOfClass:[NSTextField class]]) {
        [(NSTextField*)view setTarget:fuiSharedTarget()];
        [(NSTextField*)view setAction:@selector(onClick:)];
    }
    objc_setAssociatedObject(view, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
}

void fui_set_list_editable(void* scroll, int64_t editable) {
    id ds = objc_getAssociatedObject(scroll, kFuiDsKey);
    if (!ds) ds = objc_getAssociatedObject(scroll, kFuiTdsKey);
    if (ds)
        objc_setAssociatedObject(ds, kFuiEditableKey,
            editable ? (id)YES : nil, OBJC_ASSOCIATION_ASSIGN);
}

void fui_list_select(void* scroll, int64_t idx) {
    NSTableView* tv = (NSTableView*)[(NSScrollView*)scroll documentView];
    if (idx < 0 || idx >= [tv numberOfRows]) return;
    [tv selectRowIndexes:[NSIndexSet indexSetWithIndex:(NSUInteger)idx]
        byExtendingSelection:NO];
    [tv scrollRowToVisible:(NSInteger)idx];
    // Selection highlight only paints while the table is key view;
    // claim first responder so the active row reads as active.
    NSWindow* w = [tv window];
    if (w) [w makeFirstResponder:tv];
}

void fui_set_focus_ring(void* view, int64_t none) {
    [(NSView*)view setFocusRingType:none ? NSFocusRingTypeNone : NSFocusRingTypeDefault];
}

void fui_set_tint(void* view, double r, double g, double b) {
    NSColor* c = [NSColor colorWithRed:r green:g blue:b alpha:1.0];
    if ([(id)view respondsToSelector:@selector(setContentTintColor:)])
        [(id)view setContentTintColor:c];
}

void fui_clear_gradient(void* view) {
    CALayer* old = objc_getAssociatedObject(view, kFuiGradKey);
    if (old) [old removeFromSuperlayer];
    objc_setAssociatedObject(view, kFuiGradKey, nil, OBJC_ASSOCIATION_ASSIGN);
}

// Accessibility: VoiceOver label + help hint for any view.
void fui_set_accessibility(void* view, const char* label, const char* hint) {
    NSView* v = (NSView*)view;
    if (label) [v setAccessibilityLabel:[NSString stringWithUTF8String:label]];
    if (hint && hint[0]) [v setAccessibilityHelp:[NSString stringWithUTF8String:hint]];
}

int64_t fui_get_hidden(void* view) {
    return [(NSView*)view isHidden] ? 1 : 0;
}

void fui_remove_from_parent(void* view) {
    [(NSView*)view removeFromSuperview];
}

void fui_set_window_title(void* win, const char* title) {
    [(NSWindow*)win setTitle:title ? [NSString stringWithUTF8String:title] : @""];
}

void fui_set_window_size(void* win, double w, double h) {
    NSWindow* wn = (NSWindow*)win;
    NSRect f = [wn frame];
    f.size = NSMakeSize(w, h);
    [wn setFrame:f display:YES];
}


// ---- Multi-column table -------------------------------------------------

@interface FuiTableDS : NSObject <NSTableViewDataSource, NSTableViewDelegate> {
    NSMutableArray* _rows;
    int64_t _cbId;
}
@property (nonatomic, retain) NSMutableArray* rows;
@property (nonatomic, assign) int64_t cbId;
@end

@implementation FuiTableDS
@synthesize rows = _rows;
@synthesize cbId = _cbId;
- (NSInteger)numberOfRowsInTableView:(NSTableView*)tv {
    (void)tv;
    return (NSInteger)[_rows count];
}
- (id)tableView:(NSTableView*)tv
    objectValueForTableColumn:(NSTableColumn*)col row:(NSInteger)row {
    (void)tv;
    NSInteger ci = [tv columnWithIdentifier:[col identifier]];
    NSArray* cells = _rows[(NSUInteger)row];
    if (ci < 0 || ci >= (NSInteger)[cells count]) return @"";
    return cells[(NSUInteger)ci];
}
- (void)tableViewSelectionDidChange:(NSNotification*)n {
    NSTableView* tv = (NSTableView*)[n object];
    fui_dispatch_arg(_cbId, (int64_t)[tv selectedRow]);
}
- (BOOL)tableView:(NSTableView*)tv shouldEditTableColumn:(NSTableColumn*)col row:(NSInteger)row {
    (void)tv; (void)col; (void)row;
    // Cells are read-only unless the app opted in (ui_set_list_editable).
    return objc_getAssociatedObject(self, kFuiEditableKey) ? YES : NO;
}
@end

void* fui_table_new(void* parent, int64_t cbId) {
    NSTableView* tv = [[NSTableView alloc] init];
    [tv setRowHeight:26.0];
    [tv setFocusRingType:NSFocusRingTypeNone];
    FuiTableDS* ds = [[FuiTableDS alloc] init];
    [ds setRows:[NSMutableArray array]];
    [ds setCbId:cbId];
    [tv setDataSource:ds];
    [tv setDelegate:ds];
    NSScrollView* sv = [[NSScrollView alloc] init];
    [sv setDocumentView:tv];
    [sv setHasVerticalScroller:YES];
    [sv setHasHorizontalScroller:YES];
    [sv setBorderType:NSLineBorder];
    [sv setFocusRingType:NSFocusRingTypeNone];
    objc_setAssociatedObject(sv, kFuiTdsKey, ds, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    fui_add_to_parent((NSView*)parent, sv);
    [sv setTranslatesAutoresizingMaskIntoConstraints:NO];
    [[sv.widthAnchor constraintEqualToConstant:560.0] setActive:YES];
    [[sv.heightAnchor constraintEqualToConstant:260.0] setActive:YES];
    return (void*)sv;
}

void fui_table_add_column(void* scrollView, const char* title, double width) {
    NSScrollView* sv = (NSScrollView*)scrollView;
    NSTableView* tv = (NSTableView*)[sv documentView];
    NSString* ident = [NSString stringWithFormat:@"col%lu",
        (unsigned long)[[tv tableColumns] count]];
    NSTableColumn* col = [[NSTableColumn alloc] initWithIdentifier:ident];
    [[col headerCell] setStringValue:
        title ? [NSString stringWithUTF8String:title] : @""];
    [col setWidth:width];
    [tv addTableColumn:col];
}

// One row per call; cells are separated by "|" in the Flint string.
void fui_table_add_row(void* scrollView, const char* text) {
    FuiTableDS* ds = objc_getAssociatedObject(scrollView, kFuiTdsKey);
    if (!ds) return;
    NSString* s = text ? [NSString stringWithUTF8String:text] : @"";
    NSArray* cells = [s componentsSeparatedByString:@"|"];
    [[ds rows] addObject:[NSMutableArray arrayWithArray:cells]];
    [[(NSScrollView*)scrollView documentView] reloadData];
}

void fui_table_clear(void* scrollView) {
    FuiTableDS* ds = objc_getAssociatedObject(scrollView, kFuiTdsKey);
    if (!ds) return;
    [[ds rows] removeAllObjects];
    [[(NSScrollView*)scrollView documentView] reloadData];
}

// ---- Popover ------------------------------------------------------------

@interface FuiPopoverDelegate : NSObject <NSPopoverDelegate>
@end

@implementation FuiPopoverDelegate
- (void)popoverDidClose:(NSNotification*)n {
    (void)n;
}
- (void)popoverWillClose:(NSNotification*)n {
    NSPopover* pop = [n object];
    int64_t cbId = (int64_t)objc_getAssociatedObject(pop, kFuiCbKey);
    if (cbId) fui_dispatch_arg(cbId, 0);
}
@end

static FuiPopoverDelegate* fuiPopoverDelegate(void) {
    static FuiPopoverDelegate* d = nil;
    if (!d) d = [[FuiPopoverDelegate alloc] init];
    return d;
}

void* fui_popover_new(int64_t cbId) {
    NSPopover* pop = [[NSPopover alloc] init];
    [pop setBehavior:NSPopoverBehaviorTransient];
    [pop setDelegate:fuiPopoverDelegate()];
    objc_setAssociatedObject(pop, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
    NSViewController* vc = [[NSViewController alloc] init];
    NSStackView* stack = [[NSStackView alloc] init];
    [stack setOrientation:NSUserInterfaceLayoutOrientationVertical];
    [stack setSpacing:10.0];
    [stack setAlignment:NSLayoutAttributeCenterX];
    [vc setView:stack];
    [vc setPreferredContentSize:NSMakeSize(340.0, 240.0)];
    [pop setContentViewController:vc];
    objc_setAssociatedObject(pop, kFuiVcKey, vc, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    objc_setAssociatedObject(pop, kFuiRootKey, stack, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return (void*)pop;
}

void* fui_popover_content(void* pop) {
    return objc_getAssociatedObject(pop, kFuiRootKey);
}

void fui_popover_show(void* pop, void* anchorView) {
    NSPopover* p = (NSPopover*)pop;
    NSView* a = (NSView*)anchorView;
    // Defer one run-loop turn: a show requested before the window is
    // first displayed (e.g. via ui_perform_key at startup) is dropped.
    dispatch_async(dispatch_get_main_queue(), ^{
        [p showRelativeToRect:[a bounds] ofView:a
            preferredEdge:NSRectEdgeMaxY];
    });
}

void fui_popover_close(void* pop) {
    [(NSPopover*)pop performClose:nil];
}


// ---- Toolbar, tabs, scrolling, gradients -------------------------------

@interface FuiToolbarDelegate : NSObject <NSToolbarDelegate>
@end

@implementation FuiToolbarDelegate
- (NSToolbarItem*)toolbar:(NSToolbar*)tb
    itemForItemIdentifier:(NSString*)identifier
    willBeInsertedIntoToolbar:(BOOL)flag {
    (void)flag;
    NSDictionary* items = objc_getAssociatedObject(tb, kFuiTbitemsKey);
    return items[identifier];
}
- (NSArray*)toolbarDefaultItemIdentifiers:(NSToolbar*)tb {
    return [objc_getAssociatedObject(tb, kFuiTbidsKey) copy];
}
- (NSArray*)toolbarAllowedItemIdentifiers:(NSToolbar*)tb {
    return [objc_getAssociatedObject(tb, kFuiTbidsKey) copy];
}
- (NSArray*)toolbarSelectableItemIdentifiers:(NSToolbar*)tb {
    (void)tb;
    return @[];
}
@end

static FuiToolbarDelegate* fuiToolbarDelegate(void) {
    static FuiToolbarDelegate* d = nil;
    if (!d) d = [[FuiToolbarDelegate alloc] init];
    return d;
}

static NSToolbarItem* fui_toolbar_add(void* tb, NSString* ident,
                                      NSView* view, NSString* label) {
    NSToolbarItem* it = [[NSToolbarItem alloc] initWithItemIdentifier:ident];
    [it setLabel:label];
    [it setPaletteLabel:label];
    [it setToolTip:label];
    [it setView:view];
    NSMutableDictionary* items = objc_getAssociatedObject(tb, kFuiTbitemsKey);
    items[ident] = it;
    NSMutableArray* ids = objc_getAssociatedObject(tb, kFuiTbidsKey);
    [ids addObject:ident];
    return it;
}

void* fui_toolbar_new(void* win) {
    NSToolbar* tb = [[NSToolbar alloc] initWithIdentifier:@"flint.main"];
    [tb setDelegate:fuiToolbarDelegate()];
    [tb setAllowsUserCustomization:NO];
    [tb setDisplayMode:NSToolbarDisplayModeIconAndLabel];
    [tb setVisible:YES];
    objc_setAssociatedObject(tb, kFuiTbitemsKey,
        [NSMutableDictionary dictionary], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    objc_setAssociatedObject(tb, kFuiTbidsKey,
        [NSMutableArray array], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    objc_setAssociatedObject(tb, kFuiTbwinKey, (NSWindow*)win, OBJC_ASSOCIATION_ASSIGN);
    return (void*)tb;
}

// Attach after all items are added: AppKit reads the identifier list
// once at attach time, so attaching early hides later items.
void fui_toolbar_attach(void* tb) {
    NSWindow* w = objc_getAssociatedObject(tb, kFuiTbwinKey);
    if (!w) return;
    [w setToolbar:(NSToolbar*)tb];
    if (@available(macOS 11.0, *)) [w setToolbarStyle:NSWindowToolbarStyleUnified];
}

void* fui_toolbar_button(void* tb, const char* label, const char* symbol,
                         int64_t cbId, int64_t arg) {
    NSString* t = label ? [NSString stringWithUTF8String:label] : @"";
    NSButton* b = [NSButton buttonWithTitle:t
        target:fuiSharedTarget() action:@selector(onClick:)];
    [b setBezelStyle:NSBezelStyleRounded];
    if (symbol && symbol[0]) {
        NSImage* img = [NSImage imageWithSystemSymbolName:
            [NSString stringWithUTF8String:symbol] accessibilityDescription:nil];
        if (img) {
            [b setImage:img];
            [b setImagePosition:NSImageLeft];
        }
    }
    objc_setAssociatedObject(b, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
    objc_setAssociatedObject(b, kFuiArgKey, (id)(uintptr_t)arg, OBJC_ASSOCIATION_ASSIGN);
    NSString* ident = [NSString stringWithFormat:@"flint.btn.%p", b];
    fui_toolbar_add(tb, ident, b, t);
    return (void*)b;
}

void* fui_toolbar_search(void* tb, const char* placeholder, int64_t cbId) {
    NSSearchField* sf = [[NSSearchField alloc] init];
    [sf setPlaceholderString:
        placeholder ? [NSString stringWithUTF8String:placeholder] : @"Search"];
    [sf setTarget:fuiSharedTarget()];
    [sf setAction:@selector(onClick:)];
    objc_setAssociatedObject(sf, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
    [sf setTranslatesAutoresizingMaskIntoConstraints:NO];
    [[sf.widthAnchor constraintEqualToConstant:220.0] setActive:YES];
    NSString* ident = [NSString stringWithFormat:@"flint.search.%p", sf];
    fui_toolbar_add(tb, ident, sf, @"Search");
    return (void*)sf;
}

@interface FuiTabDelegate : NSObject <NSTabViewDelegate>
@end

@implementation FuiTabDelegate
- (void)tabView:(NSTabView*)tv didSelectTabViewItem:(NSTabViewItem*)item {
    int64_t cbId = (int64_t)objc_getAssociatedObject(tv, kFuiCbKey);
    fui_dispatch_arg(cbId, (int64_t)[tv indexOfTabViewItem:item]);
}
@end

static FuiTabDelegate* fuiTabDelegate(void) {
    static FuiTabDelegate* d = nil;
    if (!d) d = [[FuiTabDelegate alloc] init];
    return d;
}

void* fui_tab_view(void* parent, int64_t cbId) {
    NSTabView* tv = [[NSTabView alloc] init];
    [tv setDelegate:fuiTabDelegate()];
    [tv setTabPosition:NSTabPositionTop];
    objc_setAssociatedObject(tv, kFuiCbKey, (id)(uintptr_t)cbId, OBJC_ASSOCIATION_ASSIGN);
    fui_add_to_parent((NSView*)parent, tv);
    [tv setTranslatesAutoresizingMaskIntoConstraints:NO];
    NSLayoutConstraint* tw = [tv.widthAnchor constraintEqualToConstant:520.0];
    [tw setPriority:NSLayoutPriorityDefaultLow];
    [tw setActive:YES];
    NSLayoutConstraint* th = [tv.heightAnchor constraintEqualToConstant:360.0];
    [th setPriority:NSLayoutPriorityDefaultLow];
    [th setActive:YES];
    return (void*)tv;
}

// A tab whose content is a ready-made vertical stack: the caller
// builds controls by stacking into the returned view.
void fui_tab_select(void* tabView, int64_t idx) {
    NSTabView* tv = (NSTabView*)tabView;
    // Before first layout the tab view forgets a selection, so defer
    // to the next run-loop turn when it has real bounds.
    dispatch_async(dispatch_get_main_queue(), ^{
        if (idx >= 0 && idx < (int64_t)[[tv tabViewItems] count])
            [tv selectTabViewItemAtIndex:(NSInteger)idx];
    });
}

void* fui_tab_add(void* tabView, const char* title) {
    NSStackView* s = [[NSStackView alloc] init];
    [s setOrientation:NSUserInterfaceLayoutOrientationVertical];
    [s setSpacing:12.0];
    [s setAlignment:NSLayoutAttributeCenterX];
    NSTabViewItem* item = [[NSTabViewItem alloc] initWithIdentifier:
        title ? [NSString stringWithUTF8String:title] : @"Tab"];
    [item setLabel:title ? [NSString stringWithUTF8String:title] : @"Tab"];
    [item setView:s];
    [(NSTabView*)tabView addTabViewItem:item];
    return (void*)s;
}

// Scrollable content: returns an inner vertical stack to build into.
// The stack pins to the scroll width and grows past the viewport
// height when its arranged content is taller than the pane.
void* fui_scroll_view(void* parent, double spacing) {
    NSScrollView* sv = [[NSScrollView alloc] init];
    [sv setHasVerticalScroller:YES];
    [sv setBorderType:NSNoBorder];
    [sv setDrawsBackground:NO];
    NSStackView* s = [[NSStackView alloc] init];
    [s setOrientation:NSUserInterfaceLayoutOrientationVertical];
    [s setSpacing:spacing];
    [s setAlignment:NSLayoutAttributeCenterX];
    [sv setDocumentView:s];
    [s setTranslatesAutoresizingMaskIntoConstraints:NO];
    [NSLayoutConstraint activateConstraints:@[
        [s.widthAnchor constraintEqualToAnchor:[sv contentView].widthAnchor],
        [s.heightAnchor constraintGreaterThanOrEqualToAnchor:[sv contentView].heightAnchor],
    ]];
    fui_add_to_parent((NSView*)parent, sv);
    [sv setTranslatesAutoresizingMaskIntoConstraints:NO];
    // Keep a reasonable viewport but let the stack stretch it wider
    // when the surrounding layout offers more room.
    NSLayoutConstraint* sh = [sv.heightAnchor constraintEqualToConstant:340.0];
    [sh setPriority:NSLayoutPriorityDefaultLow];
    [sh setActive:YES];
    [[sv.heightAnchor constraintGreaterThanOrEqualToConstant:180.0] setActive:YES];
    return (void*)s;
}

void fui_set_gradient(void* view, double r1, double g1, double b1,
                      double r2, double g2, double b2, int64_t horizontal) {
    NSView* v = (NSView*)view;
    [v setWantsLayer:YES];
    CAGradientLayer* g = [CAGradientLayer layer];
    g.colors = @[(id)[NSColor colorWithRed:r1 green:g1 blue:b1 alpha:1.0].CGColor,
                 (id)[NSColor colorWithRed:r2 green:g2 blue:b2 alpha:1.0].CGColor];
    if (horizontal) {
        g.startPoint = CGPointMake(0.0, 0.5);
        g.endPoint = CGPointMake(1.0, 0.5);
    } else {
        g.startPoint = CGPointMake(0.5, 1.0);
        g.endPoint = CGPointMake(0.5, 0.0);
    }
    g.frame = [v bounds];
    g.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
    CALayer* old = objc_getAssociatedObject(v, kFuiGradKey);
    if (old) [old removeFromSuperlayer];
    [[v layer] insertSublayer:g atIndex:0];
    objc_setAssociatedObject(v, kFuiGradKey, g, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}






