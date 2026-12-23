// Cill Linux platform adapter (GTK4 + optional WebKitGTK).
// Compile-verified in a Linux container (see cill/README.md M7).
// The Swift frontend on Linux will call this same C surface; the
// adapter proves window/button/webview + Flint backend wiring.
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

static GtkLabel* count_label;

static void on_click(GtkButton* btn, gpointer data) {
    (void)btn; (void)data;
    int64_t n = cill_counter_next();
    char buf[64];
    snprintf(buf, sizeof buf, "Count: %lld", (long long)n);
    gtk_label_set_text(count_label, buf);
}

int cill_platform_webview_available(void) { return CILL_HAS_WEBVIEW; }

static GtkWidget* build_window(void) {
    GtkWidget* win = gtk_window_new();
    gtk_window_set_title(GTK_WINDOW(win), "Cill Linux");
    gtk_window_set_default_size(GTK_WINDOW(win), 520, 360);
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_start(box, 20);
    gtk_widget_set_margin_end(box, 20);
    gtk_widget_set_margin_top(box, 20);
    gtk_widget_set_margin_bottom(box, 20);
    GtkWidget* greet = gtk_label_new(cill_greeting());
    count_label = GTK_LABEL(gtk_label_new("Count: 0"));
    GtkWidget* btn = gtk_button_new_with_label("Increment (Flint backend)");
    g_signal_connect(btn, "clicked", G_CALLBACK(on_click), NULL);
    gtk_box_append(GTK_BOX(box), greet);
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(count_label));
    gtk_box_append(GTK_BOX(box), btn);
#if CILL_HAS_WEBVIEW
    WebKitWebView* wv = WEBKIT_WEB_VIEW(webkit_web_view_new());
    webkit_web_view_load_uri(wv, "https://example.com");
    gtk_widget_set_size_request(GTK_WIDGET(wv), -1, 160);
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(wv));
#endif
    gtk_window_set_child(GTK_WINDOW(win), box);
    return win;
}

static void on_activate(GtkApplication* app, gpointer data) {
    (void)data;
    GtkWidget* win = build_window();
    gtk_application_add_window(app, GTK_WINDOW(win));
    gtk_window_present(GTK_WINDOW(win));
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "--selftest") == 0) {
        gtk_init();
        GtkWidget* win = build_window();
        // Find the button child and emit its clicked signal: the same
        // path a real click takes (handler -> Flint counter -> label).
        GtkWidget* box = gtk_window_get_child(GTK_WINDOW(win));
        GtkWidget* btn = gtk_widget_get_first_child(box);
        while (btn && !GTK_IS_BUTTON(btn)) btn = gtk_widget_get_next_sibling(btn);
        if (btn) g_signal_emit_by_name(btn, "clicked", NULL);
        const char* text = count_label ? gtk_label_get_text(count_label) : "";
        printf("linux_click_label=%s\n", text);
        printf("webview=%d\n", CILL_HAS_WEBVIEW);
        int ok = strcmp(text, "Count: 1") == 0;
        printf(ok ? "selftest ok\n" : "selftest FAILED\n");
        return ok ? 0 : 1;
    }
    GtkApplication* app = gtk_application_new("flint.cill.linux", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);
    return g_application_run(G_APPLICATION(app), argc, argv);
}
