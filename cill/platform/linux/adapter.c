// Cill Linux platform adapter implementation (see adapter.h).
#include "adapter.h"
#include <gtk/gtk.h>
#if __has_include(<webkit/webkit.h>)
#include <webkit/webkit.h>
#define CILL_HAS_WEBVIEW 1
#elif __has_include(<webkit2/webkit2.h>)
#include <webkit2/webkit2.h>
#define CILL_HAS_WEBVIEW 1
#else
#define CILL_HAS_WEBVIEW 0
#endif
#include <stdio.h>
#include <stdint.h>
#include <string.h>

int64_t cill_counter_next(void);
const char* cill_greeting(void);

struct CillLinuxWindow {
    GtkWidget* window;
    GtkWidget* button;
    GtkLabel* count_label;
};

static void on_click(GtkButton* btn, gpointer data) {
    (void)btn;
    CillLinuxWindow* self = (CillLinuxWindow*)data;
    int64_t n = cill_counter_next();
    char buf[64];
    snprintf(buf, sizeof buf, "Count: %lld", (long long)n);
    gtk_label_set_text(self->count_label, buf);
}

int cill_platform_webview_available(void) { return CILL_HAS_WEBVIEW; }

CillLinuxWindow* cill_window_new(const char* title, int width, int height) {
    CillLinuxWindow* self = (CillLinuxWindow*)calloc(1, sizeof(CillLinuxWindow));
    self->window = gtk_window_new();
    gtk_window_set_title(GTK_WINDOW(self->window), title ? title : "Cill Linux");
    gtk_window_set_default_size(GTK_WINDOW(self->window), width, height);
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_start(box, 20);
    gtk_widget_set_margin_end(box, 20);
    gtk_widget_set_margin_top(box, 20);
    gtk_widget_set_margin_bottom(box, 20);
    GtkWidget* greet = gtk_label_new(cill_greeting());
    self->count_label = GTK_LABEL(gtk_label_new("Count: 0"));
    GtkWidget* btn = gtk_button_new_with_label("Increment (Flint backend)");
    g_signal_connect(btn, "clicked", G_CALLBACK(on_click), self);
    self->button = btn;
    gtk_box_append(GTK_BOX(box), greet);
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(self->count_label));
    gtk_box_append(GTK_BOX(box), btn);
#if CILL_HAS_WEBVIEW
    WebKitWebView* wv = WEBKIT_WEB_VIEW(webkit_web_view_new());
    webkit_web_view_load_uri(wv, "https://example.com");
    gtk_widget_set_size_request(GTK_WIDGET(wv), -1, 160);
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(wv));
#endif
    gtk_window_set_child(GTK_WINDOW(self->window), box);
    return self;
}

void cill_window_show(CillLinuxWindow* win) {
    if (win && win->window) gtk_window_present(GTK_WINDOW(win->window));
}

void cill_window_free(CillLinuxWindow* win) {
    if (!win) return;
    if (win->window) gtk_window_destroy(GTK_WINDOW(win->window));
    free(win);
}

static CillLinuxWindow* g_app_window;
static void on_activate(GtkApplication* app, gpointer data) {
    (void)data;
    g_app_window = cill_window_new("Cill Linux", 520, 360);
    gtk_application_add_window(app, GTK_WINDOW(g_app_window->window));
    cill_window_show(g_app_window);
}

int cill_platform_run(void) {
    GtkApplication* app = gtk_application_new("flint.cill.linux", G_APPLICATION_FLAGS_NONE);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);
    int rc = g_application_run(G_APPLICATION(app), 0, NULL);
    g_object_unref(app);
    return rc;
}

int cill_platform_selftest(void) {
    gtk_init();
    CillLinuxWindow* win = cill_window_new("Cill Linux", 520, 360);
    g_signal_emit_by_name(win->button, "clicked", NULL);
    const char* text = gtk_label_get_text(win->count_label);
    printf("linux_click_label=%s\n", text);
    printf("webview=%d\n", CILL_HAS_WEBVIEW);
    int ok = strcmp(text, "Count: 1") == 0;
    printf(ok ? "selftest ok\n" : "selftest FAILED\n");
    cill_window_free(win);
    return ok ? 0 : 1;
}
