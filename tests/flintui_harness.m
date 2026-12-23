// flintui_harness.m -- headless bridge-API regression tests.
//
// Links the real flintui_bridge.o with a recording stub for the
// Flint-side dispatcher, then drives every major API the way Flint
// code does: dispatch (segmented/menu/buttons), search filtering,
// table/grid/tab/popover/toolbar state, gradients, corner images,
// split and scroll construction. No pixels required; windows are
// created but never shown. Exit code is the failure count.

#import <AppKit/AppKit.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <string.h>

// ---- recording stub for the Flint-side dispatcher -----------------------
static int64_t gLastId = -1;
static int64_t gLastArg = -99;
static int gDispatchCount = 0;
void fui_dispatch_arg(int64_t id, int64_t arg) {
    gLastId = id;
    gLastArg = arg;
    gDispatchCount++;
}

// ---- bridge API under test ---------------------------------------------
extern void* fui_app_new(const char* title, double w, double h);
extern void* fui_window_content(void* win);
extern void* fui_vstack(void* parent, double spacing);
extern void* fui_hstack(void* parent, double spacing);
extern void* fui_set_text(void* view, const char* text);
extern const char* fui_get_text(void* view);
extern void fui_set_corner(void* view, double radius);
extern void fui_set_gradient(void* view, double r1, double g1, double b1,
                             double r2, double g2, double b2, int64_t horiz);
extern void* fui_image_view(void* parent, const char* path);
extern void* fui_text_view_editable(void* parent, int64_t cbId);
extern void* fui_toolbar_new(void* win);
extern void* fui_toolbar_attach(void* tb);
extern void* fui_toolbar_button(void* tb, const char* label, const char* symbol, int64_t cbId, int64_t arg);
extern void* fui_toolbar_search(void* tb, const char* placeholder, int64_t cbId);
extern void* fui_tab_view(void* parent, int64_t cbId);
extern void* fui_tab_add(void* tabView, const char* title);
extern void fui_tab_select(void* tabView, int64_t idx);
extern void* fui_scroll_view(void* parent, double spacing);
extern void* fui_split_view(void* parent, int64_t vertical);
extern void fui_set_split_position(void* split, double pos);
extern void* fui_segmented_new(void* parent, int64_t cbId);
extern void fui_segmented_add(void* seg, const char* label);
extern int64_t fui_segmented_get(void* seg);
extern void fui_segmented_select(void* seg, int64_t idx);
extern void* fui_search_list_new(void* parent, const char* placeholder, int64_t cbId);
extern void* fui_search_field(void* stack);
extern void fui_search_list_add(void* stack, const char* text);
extern void fui_search_apply(void* stack);
extern void* fui_table_new(void* parent, int64_t cbId);
extern void fui_table_add_column(void* scroll, const char* title, double width);
extern void fui_table_add_row(void* scroll, const char* text);
extern void* fui_grid_new(void* parent, int64_t cbId);
extern void fui_grid_add_item(void* scroll, const char* icon, const char* title);
extern void* fui_popover_new(int64_t cbId);
extern void* fui_popover_content(void* pop);
extern void fui_popover_close(void* pop);
extern void* fui_popup_new(void* parent, int64_t cbId);
extern void fui_popup_add(void* popup, const char* label);
extern int64_t fui_popup_get(void* popup);
extern void fui_popup_select(void* popup, int64_t idx);
extern void* fui_alert_new(const char* title, const char* message);
extern void fui_alert_add_button(void* alert, const char* label);
extern void* fui_textfield_secure(void* parent, const char* placeholder);
extern void* fui_color_well(void* parent, double r, double g, double b, int64_t cbId);
extern int64_t fui_get_color(void* view);
extern void fui_set_view_menu(void* view, void* menu);
extern void* fui_date_picker_new(void* parent, int64_t cbId);
extern int64_t fui_date_get(void* picker);
extern void fui_date_set(void* picker, int64_t seconds);
extern void* fui_combo_new(void* parent, int64_t cbId);
extern void fui_combo_add(void* combo, const char* label);
extern const char* fui_combo_get(void* combo);
extern void fui_combo_set(void* combo, const char* text);
extern void* fui_draggable(void* parent, const char* text, int64_t dropCbId, int64_t dragEndCbId);
extern const char* fui_drop_get(void* view);
extern void fui_animate_frame_curve(void* view, double x, double y, double w, double h, double dur, int64_t curve);
extern void fui_set_window_title(void* win, const char* title);
extern void* fui_textfield(void* parent, const char* placeholder);
extern void fui_set_field_action(void* view, int64_t cbId);
extern void* fui_search_list_new(void* parent, const char* placeholder, int64_t cbId);
extern void fui_set_accessibility(void* view, const char* label, const char* hint);
extern void* fui_label(void* parent, const char* text);
extern void fui_remove_from_parent(void* view);
extern void* fui_menu_new(const char* title);
extern void fui_add_menu(void* menu);
extern void fui_menu_item(void* menu, const char* title, const char* key, int64_t modifiers, int64_t cbId, int64_t arg);
extern int64_t fui_perform_key(const char* key, int64_t modifiers);

// Minimal redeclaration so the harness can read list data sources
// (same class the bridge uses; selectors are what matter at runtime).
extern const char* kFuiSvKey;
extern const char* kFuiDsKey;
extern const char* kFuiTvKey;
@interface FuiListDS : NSObject
@property (nonatomic, retain) NSArray* items;
- (BOOL)tableView:(NSTableView*)tv shouldEditTableColumn:(NSTableColumn*)col row:(NSInteger)row;
@end

static int gPass = 0, gFail = 0;
#define CHECK(cond, name) do { \
    if (cond) { gPass++; printf("ok: %s\n", name); } \
    else { gFail++; printf("FAIL: %s\n", name); } \
} while (0)


// Minimal NSDraggingInfo stub carrying a string pasteboard.
@interface FakeDragInfo : NSObject <NSDraggingInfo> { NSPasteboard* _pb; }
- (instancetype)initWithPasteboard:(NSPasteboard*)pb;
@end
@implementation FakeDragInfo
- (instancetype)initWithPasteboard:(NSPasteboard*)pb { self = [super init]; _pb = pb; return self; }
- (NSPasteboard*)draggingPasteboard { return _pb; }
- (NSDragOperation)draggingOperation { return NSDragOperationCopy; }
- (id<NSDraggingSource>)draggingSource { return nil; }
- (NSPoint)draggingLocation { return NSZeroPoint; }
- (NSRect)draggingFrame { return NSZeroRect; }
- (NSInteger)draggingSequenceNumber { return 0; }
- (NSImage*)draggedImage { return nil; }
- (NSPoint)draggedImageLocation { return NSZeroPoint; }
- (NSImage*)draggedImageForKey:(NSDraggingImageComponentKey)key { (void)key; return nil; }
- (NSArray*)draggedImageComponents { return @[]; }
- (NSPasteboard*)dragSourcePasteboard { return _pb; }
- (id)dragSourceObject { return nil; }
- (void)enumerateDraggingItemsWithOptions:(NSDraggingItemEnumerationOptions)opts
    forEachHandler:(void (^)(NSDraggingItem*, NSInteger, BOOL*))handler { (void)opts; (void)handler; }
- (NSInteger)numberOfValidItemsForDropAbove:(BOOL)above { (void)above; return 1; }
- (NSRect)rectForItemAtIndex:(NSInteger)i { (void)i; return NSZeroRect; }
@end

int main(void) {
    @autoreleasepool {
    [NSApplication sharedApplication];
    void* win = fui_app_new("Harness", 800, 600);
    NSView* content = (NSView*)fui_window_content(win);
    CHECK(content != nil, "window content view");

    // --- segmented control + dynamic dispatch arg ---
    void* seg = fui_segmented_new(content, 42);
    fui_segmented_add(seg, "All");
    fui_segmented_add(seg, "Active");
    fui_segmented_add(seg, "Away");
    fui_segmented_select(seg, 2);
    CHECK(fui_segmented_get(seg) == 2, "segmented select/get");
    int before = gDispatchCount;
    NSSegmentedControl* segCtl = (NSSegmentedControl*)seg;
    [segCtl sendAction:[segCtl action] to:[segCtl target]];
    CHECK(gDispatchCount == before + 1 && gLastId == 42 && gLastArg == 2,
          "segmented action dispatches live selection");

    // --- menu shortcut via performKeyEquivalent ---
    void* menu = fui_menu_new("File");
    fui_add_menu(menu);
    fui_menu_item(menu, "Ping", "p", 1048576, 77, 0);
    before = gDispatchCount;
    int64_t handled = fui_perform_key("p", 1048576);
    CHECK(handled == 1 && gDispatchCount == before + 1 && gLastId == 77,
          "Cmd+P menu dispatch via performKeyEquivalent");
    CHECK(fui_perform_key("z", 1048576) == 0, "unbound shortcut unhandled");

    // --- searchable list filtering (bridge-side) ---
    void* list = fui_search_list_new(content, "Search", 7);
    fui_search_list_add(list, "Mukesh - Active");
    fui_search_list_add(list, "Ada - Active");
    fui_search_list_add(list, "Grace - Away");
    fui_search_list_add(list, "Alan - Active");
    NSScrollView* sv = objc_getAssociatedObject(list, kFuiSvKey);
    FuiListDS* ds = objc_getAssociatedObject(sv, kFuiDsKey);
    CHECK([[ds items] count] == 4, "search list initial items");
    NSSearchField* field = (NSSearchField*)fui_search_field(list);
    [field setStringValue:@"da"];
    fui_search_apply(list);
    CHECK([[ds items] count] == 1 &&
          [[[ds items] objectAtIndex:0] containsString:@"Ada"],
          "search apply filters to Ada");
    // Live path: delegate controlTextDidChange filters + dispatches.
    [field setStringValue:@"a"];
    before = gDispatchCount;
    NSNotification* n = [NSNotification notificationWithName:NSTextDidChangeNotification object:field];
    [[field delegate] controlTextDidChange:n];
    CHECK([[ds items] count] == 4, "live filter with 'a' matches all 4");
    CHECK(gDispatchCount == before + 1 && gLastId == 7,
          "search typing dispatched to Flint callback");

    // --- multi-column table ---
    void* tbl = fui_table_new(content, 9);
    fui_table_add_column(tbl, "Name", 160);
    fui_table_add_column(tbl, "Status", 160);
    fui_table_add_row(tbl, "Ada|Active");
    fui_table_add_row(tbl, "Grace|Away");
    NSTableView* tvp = (NSTableView*)[(NSScrollView*)tbl documentView];
    CHECK([tvp numberOfRows] == 2, "table rows");
    CHECK([[tvp tableColumns] count] == 2, "table columns");

    // --- grid ---
    void* grid = fui_grid_new(content, 11);
    fui_grid_add_item(grid, "symbol:star.fill", "Favorites");
    fui_grid_add_item(grid, "examples/assets/hero-final.jpg", "Photo");
    NSCollectionView* cv = (NSCollectionView*)[(NSScrollView*)grid documentView];
    CHECK([[cv dataSource] collectionView:cv numberOfItemsInSection:0] == 2,
          "grid items");

    // --- popover construction ---
    void* pop = fui_popover_new(13);
    NSView* pc = (NSStackView*)fui_popover_content(pop);
    CHECK(pc != nil && [pc isKindOfClass:[NSStackView class]], "popover content stack");
    fui_popover_close(pop); // no crash when never shown

    // --- toolbar ---
    void* tb = fui_toolbar_new(win);
    fui_toolbar_button(tb, "Theme", "paintpalette", 21, 0);
    fui_toolbar_search(tb, "Search", 22);
    fui_toolbar_attach(tb);
    CHECK([(NSWindow*)win toolbar] == (NSToolbar*)tb, "toolbar attached to window");
    NSArray* ids = [[(NSToolbar*)tb delegate] toolbarDefaultItemIdentifiers:(NSToolbar*)tb];
    CHECK([ids count] == 2, "toolbar has button+search identifiers");

    // --- tabs + async select ---
    void* tabs = fui_tab_view(content, 31);
    fui_tab_add(tabs, "One");
    fui_tab_add(tabs, "Two");
    CHECK([[(NSTabView*)tabs tabViewItems] count] == 2, "tab count");
    before = gDispatchCount;
    fui_tab_select(tabs, 1);
    [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.5]];
    CHECK([[[(NSTabView*)tabs selectedTabViewItem] label] isEqualToString:@"Two"],
          "async tab select sticks");
    CHECK(gDispatchCount > before && gLastArg == 1, "tab selection dispatched");

    // --- split + scroll construction ---
    void* split = fui_split_view(content, 1);
    fui_vstack(split, 8);
    fui_vstack(split, 8);
    CHECK([[(NSSplitView*)split subviews] count] >= 2, "split panes");
    fui_set_split_position(split, 200);
    [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.5]];
    double spos = [[[(NSSplitView*)split subviews] objectAtIndex:0] frame].size.width; // first pane width == divider position (vertical split)
    CHECK(spos > 150 && spos < 260, "split divider position sticks");
    void* sc = fui_scroll_view(content, 10);
    CHECK([(NSView*)sc isKindOfClass:[NSStackView class]], "scroll returns content stack");

    // --- gradient replacement (no stacked layers) ---
    NSView* gv = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 100, 80)];
    fui_set_gradient(gv, 1, 0, 0, 0, 0, 1, 1);
    fui_set_gradient(gv, 0, 1, 0, 0, 0, 1, 0);
    CHECK([[[gv layer] sublayers] count] >= 1, "gradient layer installed");

    // --- corner on detached image view ---
    NSView* detached = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 400, 300)];
    void* iv = fui_image_view(detached, "examples/assets/hero-final.jpg");
    fui_set_corner(iv, 12);
    CHECK([(NSView*)iv layer] != nil &&
          [(NSView*)iv layer].cornerRadius == 12 &&
          [(NSImageView*)iv image] != nil,
          "corner image view layer+image");

    // --- editable text view get/set + change dispatch ---
    void* ed = fui_text_view_editable(content, 55);
    NSTextView* etv = objc_getAssociatedObject(ed, kFuiTvKey);
    CHECK(etv != nil && [etv isEditable], "editable text view");
    fui_set_text(ed, "hello harness");
    CHECK(strcmp(fui_get_text(ed), "hello harness") == 0, "editor get/set text");
    before = gDispatchCount;
    NSNotification* en = [NSNotification notificationWithName:NSTextDidChangeNotification object:etv];
    [[etv delegate] textDidChange:en];
    CHECK(gDispatchCount == before + 1 && gLastId == 55,
          "editor textDidChange dispatched");

    // --- popup dispatch (live index arg) ---
    void* popup = fui_popup_new(content, 61);
    fui_popup_add(popup, "Small");
    fui_popup_add(popup, "Large");
    fui_popup_select(popup, 1);
    CHECK(fui_popup_get(popup) == 1, "popup select/get");
    before = gDispatchCount;
    [(NSPopUpButton*)popup sendAction:[(NSPopUpButton*)popup action] to:[(NSPopUpButton*)popup target]];
    CHECK(gDispatchCount == before + 1 && gLastId == 61 && gLastArg == 1,
          "popup action dispatches selected index");

    // --- secure field roundtrip ---
    void* sec = fui_textfield_secure(content, "Password");
    fui_set_text(sec, "s3cret");
    CHECK(strcmp(fui_get_text(sec), "s3cret") == 0, "secure field get/set");

    // --- color well packed color ---
    void* well = fui_color_well(content, 1.0, 0.0, 0.0, 62);
    CHECK(fui_get_color(well) == 0xFF0000, "color well packed red");

    // --- alert construction (never run: modal would block harness) ---
    void* alert = fui_alert_new("Title", "Message");
    fui_alert_add_button(alert, "OK");
    CHECK([(NSAlert*)alert buttons] != nil && [[(NSAlert*)alert buttons] count] == 1,
          "alert construction");

    // --- context menu attachment ---
    void* ctxmenu = fui_menu_new("Box");
    NSView* host = [[NSView alloc] init];
    fui_set_view_menu(host, ctxmenu);
    CHECK([host menu] == (NSMenu*)ctxmenu, "context menu attached");

    // --- date picker roundtrip + dispatch ---
    void* dp = fui_date_picker_new(content, 71);
    fui_date_set(dp, 1700000000);
    CHECK(fui_date_get(dp) == 1700000000, "date picker set/get epoch");
    before = gDispatchCount;
    [(NSDatePicker*)dp sendAction:[(NSDatePicker*)dp action] to:[(NSDatePicker*)dp target]];
    CHECK(gDispatchCount == before + 1 && gLastId == 71, "date action dispatched");

    // --- combo box get/set + dispatch ---
    void* cmb = fui_combo_new(content, 72);
    fui_combo_add(cmb, "Alpha");
    fui_combo_add(cmb, "Beta");
    fui_combo_set(cmb, "Beta");
    CHECK(strcmp(fui_combo_get(cmb), "Beta") == 0, "combo set/get");
    before = gDispatchCount;
    [(NSComboBox*)cmb sendAction:[(NSComboBox*)cmb action] to:[(NSComboBox*)cmb target]];
    CHECK(gDispatchCount == before + 1 && gLastId == 72, "combo action dispatched");

    // --- drag and drop destination ---
    void* zone = fui_draggable(content, "hello.txt", 81, 82);
    NSPasteboard* pb = [NSPasteboard pasteboardWithUniqueName];
    [pb clearContents];
    [pb setString:@"dropped-payload" forType:NSPasteboardTypeString];
    FakeDragInfo* info = [[FakeDragInfo alloc] initWithPasteboard:pb];
    before = gDispatchCount;
    BOOL performed = [(NSView*)zone performDragOperation:(id<NSDraggingInfo>)info];
    CHECK(performed && gDispatchCount == before + 1 && gLastId == 81,
          "drop operation dispatched to Flint");
    CHECK(strcmp(fui_drop_get(zone), "dropped-payload") == 0,
          "dropped text readable via fui_drop_get");

    // --- animation curve completes to target frame ---
    NSView* av = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 50, 50)];
    [content addSubview:av];
    fui_animate_frame_curve(av, 120, 30, 60, 60, 0.25, 2);
    [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:1.2]];
    CHECK(fabs([av frame].origin.x - 120) < 2.0 && fabs([av frame].size.width - 60) < 2.0,
          "ease-out frame animation lands on target");

    fui_set_window_title(win, "Prism & Friends");
    CHECK([[(NSWindow*)win title] isEqualToString:@"Prism & Friends"], "window title set");

    // --- text field Enter action ---
    void* tf = fui_textfield(content, "Address");
    fui_set_field_action(tf, 91);
    before = gDispatchCount;
    [(NSTextField*)tf sendAction:[(NSTextField*)tf action] to:[(NSTextField*)tf target]];
    CHECK(gDispatchCount == before + 1 && gLastId == 91, "field action dispatched (Enter path)");

    // --- list cells are read-only by default ---
    void* anyList = fui_search_list_new(content, "S", 93);
    NSScrollView* lsv = objc_getAssociatedObject(anyList, "fui.sv");
    FuiListDS* lds = objc_getAssociatedObject(lsv, "fui.ds");
    NSTableView* ltv = (NSTableView*)[lsv documentView];
    CHECK([lds tableView:ltv shouldEditTableColumn:nil row:0] == NO,
          "list cells non-editable by default");

    // --- accessibility label/hint ---
    void* alabel = fui_label(content, "Hello");
    fui_set_accessibility(alabel, "Greeting", "A friendly label");
    CHECK([[(NSView*)alabel accessibilityLabel] isEqualToString:@"Greeting"] &&
          [[(NSView*)alabel accessibilityHelp] isEqualToString:@"A friendly label"],
          "accessibility label+hint set");

    // --- view removal (unmount detach) ---
    NSView* fleeting = [[NSView alloc] init];
    [content addSubview:fleeting];
    fui_remove_from_parent(fleeting);
    CHECK([fleeting superview] == nil, "removeFromSuperview detaches view");

    printf("harness: %d passed, %d failed\n", gPass, gFail);
    return gFail ? 1 : 0;
    }
}
