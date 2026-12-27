/* scroll: scroll the same 250 rows full screen as fast as frames come; report fps and CPU use */
#include <gtk/gtk.h>
#include <sys/resource.h>
static GtkWidget *w, *sw; static GMainLoop *l; static int n; static double d = 5, c0; static gint64 t0;
static double cpu(void) { struct rusage r; getrusage(RUSAGE_SELF, &r); return r.ru_utime.tv_sec + r.ru_stime.tv_sec + (r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e6; }
static gboolean tick(GtkWidget *x, GdkFrameClock *k, gpointer p)
{
	GtkAdjustment *a = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(sw)); double v = gtk_adjustment_get_value(a) + d; gint64 now = g_get_monotonic_time();
	if (v < 0 || v > gtk_adjustment_get_upper(a) - gtk_adjustment_get_page_size(a)) d = -d;
	gtk_adjustment_set_value(a, v); n++;
	if (!t0 && n > 30) { t0 = now; n = 0; c0 = cpu(); }
	else if (t0 && now - t0 > 7000000) {
		double s = (now - t0) / 1e6;
		g_print("RESULT %s gtk 4.%u %dx%d fps %.1f app cpu %.0f%%\n", G_OBJECT_TYPE_NAME(gtk_native_get_renderer(GTK_NATIVE(w))), gtk_get_minor_version(), gtk_widget_get_width(w), gtk_widget_get_height(w), n / s, 100 * (cpu() - c0) / s);
		g_main_loop_quit(l); return FALSE;
	}
	return TRUE;
}
static gboolean quit(gpointer p) { g_main_loop_quit(l); return FALSE; }
int main(int argc, char **argv)
{
	gtk_init();
	if (argc > 1) { GtkCssProvider *p = gtk_css_provider_new(); gtk_css_provider_load_from_string(p, ".c{border-radius:12px;background:#ffffff;border:1px solid #cccccc;margin:4px;padding:6px}"); gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(p), 800); }
	GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	for (int i = 0; i < 250; i++) {
		GtkWidget *b = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12), *e = gtk_label_new("details"); char *t = g_strdup_printf("Row number %d: some text to draw", i);
		gtk_box_append(GTK_BOX(b), gtk_image_new_from_icon_name("folder-symbolic")); gtk_box_append(GTK_BOX(b), gtk_label_new(t)); g_free(t);
		gtk_widget_set_hexpand(e, TRUE); gtk_label_set_xalign(GTK_LABEL(e), 1); gtk_box_append(GTK_BOX(b), e); gtk_widget_add_css_class(b, "c"); gtk_box_append(GTK_BOX(col), b);
	}
	w = gtk_window_new(); sw = gtk_scrolled_window_new(); gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sw), col); gtk_window_set_child(GTK_WINDOW(w), sw); gtk_window_fullscreen(GTK_WINDOW(w)); gtk_window_present(GTK_WINDOW(w));
	gtk_widget_add_tick_callback(sw, tick, NULL, NULL); g_timeout_add_seconds(25, quit, NULL); l = g_main_loop_new(NULL, FALSE); g_main_loop_run(l); return 0;
}
