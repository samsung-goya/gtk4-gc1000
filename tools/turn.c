#include <gtk/gtk.h>
#include <string.h>
/* compares every quarter turn and mirroring of a small picture with the CPU renderer */
static GdkTexture *pic (void) { int w = 64, h = 40; guchar *d = g_malloc (w * h * 4); for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) { guchar *p = d + (y * w + x) * 4; int q = (y >= h / 2) * 2 + (x >= w / 2); p[0] = q == 0 || q == 3 ? 255 : 0; p[1] = q == 1 || q == 3 ? 255 : 0; p[2] = q == 2 ? 255 : 0; p[3] = 255; }
  GBytes *b = g_bytes_new_take (d, w * h * 4); return gdk_memory_texture_new (w, h, GDK_MEMORY_R8G8B8A8, b, w * 4); }
int main (void) { gtk_init (); GdkSurface *sf = gdk_surface_new_toplevel (gdk_display_get_default ()); GError *e = NULL; int bad = 0;
  GskRenderer *a = gsk_renderer_new_for_surface (sf), *c = gsk_cairo_renderer_new (); if (!gsk_renderer_realize_for_display (c, gdk_display_get_default (), &e)) g_error ("%s", e->message);
  g_print ("%s against %s\n", G_OBJECT_TYPE_NAME (a), G_OBJECT_TYPE_NAME (c)); GdkTexture *t = pic ();
  for (int k = 0; k < 16; k++) { GtkSnapshot *s = gtk_snapshot_new (); gboolean clip = k >= 8; if (clip) gtk_snapshot_push_clip (s, &GRAPHENE_RECT_INIT (20, 30, 90, 70));
    gtk_snapshot_translate (s, &GRAPHENE_POINT_INIT (80, 80)); gtk_snapshot_rotate (s, (k & 3) * 90); if (k & 4) gtk_snapshot_scale (s, -1, 1); gtk_snapshot_translate (s, &GRAPHENE_POINT_INIT (-60, -36)); gtk_snapshot_append_texture (s, t, &GRAPHENE_RECT_INIT (0, 0, 128, 80)); if (clip) gtk_snapshot_pop (s);
    GskRenderNode *n = gtk_snapshot_free_to_node (s); graphene_rect_t v = GRAPHENE_RECT_INIT (0, 0, 160, 160); GdkTexture *x = gsk_renderer_render_texture (a, n, &v), *y = gsk_renderer_render_texture (c, n, &v); static guchar p[160*160*4], q[160*160*4]; gdk_texture_download (x, p, 640); gdk_texture_download (y, q, 640);
    int diff = 0; for (int i = 0; i < 160*160; i++) { int m = 0; for (int j = 0; j < 4; j++) m = MAX (m, abs (p[i*4+j] - q[i*4+j])); diff += m > 140; } g_print ("turn %3d%s%s: %d of 25600 pixels differ\n", (k & 3) * 90, k & 4 ? " mirrored" : "", clip ? " clipped" : "", diff); bad += diff > 200; g_object_unref (x); g_object_unref (y); gsk_render_node_unref (n); }
  g_print (bad ? "FAILED %d\n" : "all right\n", bad); return bad != 0; }
