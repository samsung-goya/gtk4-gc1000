#!/usr/bin/env python3
# patch.py GTK_SOURCE: add the ES 2 renderer to GTK 4.24
import sys, shutil, os
g = sys.argv[1]; here = os.path.dirname(os.path.abspath(__file__))
def edit(p, reps):
    p = os.path.join(g, p); s = open(p).read()
    for a, b in reps:
        if b in s: continue
        assert s.count(a) == 1, (p, s.count(a), a)
        s = s.replace(a, b)
    open(p, 'w').write(s)
for f in ('gskes2renderer.c', 'gskes2renderer.h'): shutil.copy(os.path.join(here, 'src', f), os.path.join(g, 'gsk', f))
edit('gsk/meson.build', [("  'gskcairorenderer.c',\n", "  'gskcairorenderer.c',\n  'gskes2renderer.c',\n")])
edit('gdk/gdkglversionprivate.h', [
    ('#define GDK_GL_MIN_GLES_VERSION GDK_GL_VERSION_INIT (3, 0)', '#define GDK_GL_MIN_GLES_VERSION GDK_GL_VERSION_INIT (2, 0)'),
    ('  GDK_GL_VERSION_INIT (3, 1),\n  GDK_GL_VERSION_INIT (3, 0),\n', '  GDK_GL_VERSION_INIT (3, 1),\n  GDK_GL_VERSION_INIT (3, 0),\n  GDK_GL_VERSION_INIT (2, 0),\n')])
edit('gsk/gpu/gskglrenderer.c', [('gdk_gl_context_check_version (context, "3.3", "0.0")', 'gdk_gl_context_check_version (context, "3.3", "3.0")')])
edit('gsk/gskrenderer.c', [
    ('#include "gskcairorenderer.h"\n', '#include "gskcairorenderer.h"\n#include "gskes2renderer.h"\n#include "gdk/gdkglcontextprivate.h"\n'),
    ('''  else if (g_ascii_strcasecmp (renderer_name, "gl") == 0 ||''', '''  else if (g_ascii_strcasecmp (renderer_name, "es2") == 0)
    return GSK_TYPE_ES2_RENDERER;
  else if (g_ascii_strcasecmp (renderer_name, "gl") == 0 ||'''),
    ('''                        "    opengl - Use the OpenGL renderer\\n"''', '''                        "       es2 - Use the renderer for GPUs with OpenGL ES 2\\n"
                        "    opengl - Use the OpenGL renderer\\n"'''),
    ('''  if (!gl_supported_platform (surface, FALSE))
    return G_TYPE_INVALID;

  return GSK_TYPE_GL_RENDERER;''', '''  if (!gl_supported_platform (surface, FALSE))
    return G_TYPE_INVALID;

  if (!gdk_gl_context_check_version (gdk_display_get_gl_context (gdk_surface_get_display (surface)), "3.3", "3.0"))
    return GSK_TYPE_ES2_RENDERER;

  return GSK_TYPE_GL_RENDERER;''')])
# no ES 3 renderer to download dmabufs with: do not try and warn, use mmap
edit('gdk/gdkdmabufegl.c', [('  if (!retval)\n', '  if (!retval || !gdk_gl_context_check_version (gdk_display_get_gl_context (display), "3.0", "3.0"))\n')])
