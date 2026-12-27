/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * A renderer for old GPUs that only have OpenGL ES 2, made for the Vivante
 * GC1000. It trades exact results for speed:
 *
 * - There is one shader for nearly everything: texture times colour. Glyphs,
 *   small icons, rounded corners and shadows come from a single atlas, so that a
 *   window takes few draws.
 * - Clipping happens on the CPU. Rounded clips are cut into rows of pixels where
 *   something touches a corner.
 * - Everything is aligned to whole pixels.
 * - Opacity is applied to each node instead of the group, and blurs of content
 *   are left out.
 * - Pictures that are turned by quarters or mirrored, such as videos of phones,
 *   only get other texture coordinates.
 * - What it does not know is drawn with cairo and kept as a texture.
 * - Video is sampled from the buffers of the decoder. The GPU converts it as
 *   BT.601 with narrow range, whatever it is told, so the shader corrects that.
 */

#include "config.h"

#include "gskes2renderer.h"

#include "gskblurnode.h"
#include "gskbordernode.h"
#include "gskbordernodeprivate.h"
#include "gskclipnode.h"
#include "gskcolornode.h"
#include "gskcolornodeprivate.h"
#include "gskcontainernode.h"
#include "gskcopynode.h"
#include "gskcrossfadenode.h"
#include "gskdebugnode.h"
#include "gskdebugprivate.h"
#include "gskinsetshadownode.h"
#include "gskinsetshadownodeprivate.h"
#include "gskisolationnode.h"
#include "gsklineargradientnode.h"
#include "gskopacitynode.h"
#include "gskoutsetshadownode.h"
#include "gskoutsetshadownodeprivate.h"
#include "gskprivate.h"
#include "gskrendererprivate.h"
#include "gskrendernodeprivate.h"
#include "gskroundedclipnode.h"
#include "gskroundedrectprivate.h"
#include "gskshadownode.h"
#include "gsksubsurfacenode.h"
#include "gsktextnode.h"
#include "gsktextnodeprivate.h"
#include "gsktexturenode.h"
#include "gsktexturescalenode.h"
#include "gsktransformnode.h"
#include "gsktransformprivate.h"

#include "gdk/gdkcolorstateprivate.h"
#include "gdk/gdkdisplayprivate.h"
#include "gdk/gdkdmabufeglprivate.h"
#include "gdk/gdkdmabuftextureprivate.h"
#include "gdk/gdkdrawcontextprivate.h"
#include "gdk/gdkglcontextprivate.h"
#include "gdk/gdkgltextureprivate.h"
#include "gdk/gdkmemorytexture.h"
#include "gdk/gdktextureprivate.h"

#include <epoxy/gl.h>
#include <math.h>
#include <pango/pangocairo.h>

#ifndef GL_BGRA_EXT
#define GL_BGRA_EXT 0x80E1
#endif

#define ATLAS_SIZE 1024
#define ATLAS_MAX_ITEM 160
#define MAX_BATCH_QUADS 16383
#define MAX_CACHED_SIZE 2048
#define MAX_CACHED_PIXELS (1024 * 1024)
#define CACHE_FRAMES 180
#define SMALL_QUAD 3000

/* The last four are for dmabufs, and are created when they are needed */
enum
{
  PROGRAM_SOLID,
  PROGRAM_TEXTURE,
  PROGRAM_EXTERNAL,
  PROGRAM_EXTERNAL_709,
  PROGRAM_EXTERNAL_FULL,
  PROGRAM_EXTERNAL_709_FULL,
  N_PROGRAMS
};

typedef struct { float x, y, u, v; guint32 color; } Vertex;
typedef struct { guint first, n, texture; guint8 program, blend; } Batch;
typedef struct { float x0, y0, x1, y1; } Box;

typedef struct
{
  Box box;
  gboolean rounded;
  Box round;
  float radius[4];      /* top left, top right, bottom right, bottom left */
} Clip;

enum { TURN_SWAP = 1, TURN_FLIP_U = 2, TURN_FLIP_V = 4 };

/* Passed down the tree by value */
typedef struct
{
  float sx, sy, dx, dy;
  float opacity;
  Clip clip;
  gboolean shadow;      /* draw text in this colour, and nothing else */
  float shadow_color[4];
} State;

typedef struct { guint16 x, y, w, h; gint16 ox, oy; guint8 is_color, empty; } AtlasItem;
typedef struct { PangoFont *font; PangoGlyph glyph; float scale; guint phase; AtlasItem item; } Glyph;
typedef struct { guint32 key[4]; AtlasItem item; } Patch;

typedef struct
{
  GskRenderNode *node;
  float sx, sy;
  guint texture;        /* 0 if it is in the atlas */
  AtlasItem item;
  int width, height;
  guint64 used;
} CachedNode;

/* Shared by all windows, as their contexts share textures and programs */
typedef struct
{
  guint programs[N_PROGRAMS];
  int u_projection[N_PROGRAMS];
  guint index_buffer, vertex_buffer;
  int max_texture_size;
  gboolean has_bgra, has_external;

  guint atlas;
  int shelf_x, shelf_y, shelf_h;
  GHashTable *glyphs, *patches, *nodes;
  guint64 frame;

  GMutex lock;
  GArray *garbage;      /* textures to delete, protected by lock */
} Driver;

typedef struct { Driver *driver; guint texture, program; } TextureData;

typedef struct _GskEs2Renderer GskEs2Renderer;
typedef struct _GskEs2RendererClass GskEs2RendererClass;

struct _GskEs2Renderer
{
  GskRenderer parent_instance;

  GdkGLContext *context;
  Driver *driver;

  Vertex *vertices;
  guint n_quads, max_quads;
  GArray *batches;
  float projection[4];
  guint turn;           /* TURN_*, for the texture coordinates of new quads */
};

struct _GskEs2RendererClass { GskRendererClass parent_class; };

G_DEFINE_TYPE (GskEs2Renderer, gsk_es2_renderer, GSK_TYPE_RENDERER)

static void draw_node (GskEs2Renderer *self, const State *st, GskRenderNode *node);

/* {{{ Driver */

static const char vertex_shader[] =
  "attribute vec2 a_position;\n"
  "attribute vec2 a_uv;\n"
  "attribute vec4 a_color;\n"
  "uniform vec4 u_projection;\n"
  "varying vec2 v_uv;\n"
  "varying vec4 v_color;\n"
  "void main() {\n"
  "  gl_Position = vec4(a_position * u_projection.xy + u_projection.zw, 0.0, 1.0);\n"
  "  v_uv = a_uv;\n"
  "  v_color = a_color;\n"
  "}\n";

static const char * const fragment_shaders[N_PROGRAMS] = {
  "precision mediump float;\n"
  "varying vec4 v_color;\n"
  "void main() { gl_FragColor = v_color; }\n",
  "precision mediump float;\n"
  "uniform sampler2D u_texture;\n"
  "varying highp vec2 v_uv;\n"
  "varying vec4 v_color;\n"
  "void main() { gl_FragColor = texture2D(u_texture, v_uv) * v_color; }\n",
#define EXTERNAL_SHADER(convert) \
  "#extension GL_OES_EGL_image_external : require\n" \
  "precision mediump float;\n" \
  "uniform samplerExternalOES u_texture;\n" \
  "varying highp vec2 v_uv;\n" \
  "varying vec4 v_color;\n" \
  "void main() {\n" \
  "  vec4 c = texture2D(u_texture, v_uv);\n" \
  convert \
  "  gl_FragColor = c * v_color;\n" \
  "}\n"
/* From BT.601 to BT.709, and from narrow to full range */
#define TO_709 "  c.rgb = clamp(mat3(1.0864, 0.0965, -0.0141, -0.0723, 0.8451, -0.0277, -0.0141, 0.0584, 1.0418) * c.rgb, 0.0, 1.0);\n"
#define TO_FULL "  c.rgb = c.rgb * 0.8588 + 0.0627;\n"
  EXTERNAL_SHADER (""),
  EXTERNAL_SHADER (TO_709),
  EXTERNAL_SHADER (TO_FULL),
  EXTERNAL_SHADER (TO_FULL TO_709),
};

static guint
compile_shader (GLenum type, const char *source, GError **error)
{
  guint shader = glCreateShader (type);
  int ok = 0;

  glShaderSource (shader, 1, &source, NULL);
  glCompileShader (shader);
  glGetShaderiv (shader, GL_COMPILE_STATUS, &ok);
  if (!ok)
    {
      char log[512] = "";

      glGetShaderInfoLog (shader, sizeof (log), NULL, log);
      g_set_error (error, GDK_GL_ERROR, GDK_GL_ERROR_COMPILATION_FAILED, "%s", log);
      glDeleteShader (shader);
      return 0;
    }

  return shader;
}

static guint
create_program (const char *fragment_source, GError **error)
{
  guint program, vs, fs;
  int ok = 0;

  vs = compile_shader (GL_VERTEX_SHADER, vertex_shader, error);
  if (!vs)
    return 0;
  fs = compile_shader (GL_FRAGMENT_SHADER, fragment_source, error);
  if (!fs)
    {
      glDeleteShader (vs);
      return 0;
    }

  program = glCreateProgram ();
  glAttachShader (program, vs);
  glAttachShader (program, fs);
  glBindAttribLocation (program, 0, "a_position");
  glBindAttribLocation (program, 1, "a_uv");
  glBindAttribLocation (program, 2, "a_color");
  glLinkProgram (program);
  glDeleteShader (vs);
  glDeleteShader (fs);
  glGetProgramiv (program, GL_LINK_STATUS, &ok);
  if (!ok)
    {
      g_set_error_literal (error, GDK_GL_ERROR, GDK_GL_ERROR_LINK_FAILED, "Failed to link a program");
      glDeleteProgram (program);
      return 0;
    }

  return program;
}

static guint
glyph_hash (gconstpointer data)
{
  const Glyph *g = data;

  return GPOINTER_TO_UINT (g->font) ^ (g->glyph * 31) ^ (g->phase << 24) ^ ((guint) (g->scale * 16) << 16);
}

static gboolean
glyph_equal (gconstpointer a, gconstpointer b)
{
  const Glyph *g = a, *h = b;

  return g->font == h->font && g->glyph == h->glyph && g->phase == h->phase && g->scale == h->scale;
}

static void
glyph_free (gpointer data)
{
  Glyph *g = data;

  g_object_unref (g->font);
  g_free (g);
}

static guint
patch_hash (gconstpointer data)
{
  const Patch *p = data;

  return p->key[0] ^ (p->key[1] << 4) ^ (p->key[2] << 14) ^ (p->key[3] << 22);
}

static gboolean
patch_equal (gconstpointer a, gconstpointer b)
{
  return memcmp (((const Patch *) a)->key, ((const Patch *) b)->key, sizeof (((Patch *) 0)->key)) == 0;
}

static guint
cached_node_hash (gconstpointer data)
{
  return GPOINTER_TO_UINT (((const CachedNode *) data)->node) >> 4;
}

static gboolean
cached_node_equal (gconstpointer a, gconstpointer b)
{
  const CachedNode *c = a, *d = b;

  return c->node == d->node && c->sx == d->sx && c->sy == d->sy;
}

static void
cached_node_free (gpointer data)
{
  CachedNode *c = data;

  if (c->texture)
    glDeleteTextures (1, &c->texture);
  gsk_render_node_unref (c->node);
  g_free (c);
}

static guint
create_texture (int width, int height, const void *data)
{
  guint id;

  glGenTextures (1, &id);
  glActiveTexture (GL_TEXTURE0);
  glBindTexture (GL_TEXTURE_2D, id);
  glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glPixelStorei (GL_UNPACK_ALIGNMENT, 4);
  glTexImage2D (GL_TEXTURE_2D, 0, GL_BGRA_EXT, width, height, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, data);

  return id;
}

static void
driver_reset_atlas (Driver *d)
{
  GHashTableIter iter;
  gpointer key;
  guint32 white[16];

  g_hash_table_remove_all (d->glyphs);
  g_hash_table_remove_all (d->patches);
  g_hash_table_iter_init (&iter, d->nodes);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    if (((CachedNode *) key)->texture == 0)
      g_hash_table_iter_remove (&iter);

  /* The first texels are white, for solid quads */
  memset (white, 0xff, sizeof (white));
  glActiveTexture (GL_TEXTURE0);
  glBindTexture (GL_TEXTURE_2D, d->atlas);
  glTexSubImage2D (GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_BGRA_EXT, GL_UNSIGNED_BYTE, white);
  d->shelf_x = 6;
  d->shelf_y = 0;
  d->shelf_h = 6;
}

static gboolean
driver_load_program (Driver *d, guint i, GError **error)
{
  if (d->programs[i] == 0)
    {
      d->programs[i] = create_program (fragment_shaders[i], error);
      if (d->programs[i])
        d->u_projection[i] = glGetUniformLocation (d->programs[i], "u_projection");
    }

  return d->programs[i] != 0;
}

static Driver *
driver_get (GdkDisplay *display, GError **error)
{
  Driver *d = g_object_get_data (G_OBJECT (display), "gsk-es2-driver");
  guint16 *indices;
  guint i;

  if (d)
    return d;

  if (!epoxy_has_gl_extension ("GL_EXT_texture_format_BGRA8888"))
    {
      g_set_error_literal (error, GDK_GL_ERROR, GDK_GL_ERROR_UNSUPPORTED_FORMAT, "BGRA textures are not supported");
      return NULL;
    }

  d = g_new0 (Driver, 1);
  for (i = 0; i <= PROGRAM_TEXTURE; i++)
    {
      if (!driver_load_program (d, i, error))
        {
          g_free (d);
          return NULL;
        }
    }
  d->has_external = epoxy_has_gl_extension ("GL_OES_EGL_image_external");

  indices = g_new (guint16, MAX_BATCH_QUADS * 6);
  for (i = 0; i < MAX_BATCH_QUADS; i++)
    {
      guint16 *q = indices + i * 6, v = i * 4;

      q[0] = v; q[1] = v + 1; q[2] = v + 2;
      q[3] = v + 2; q[4] = v + 1; q[5] = v + 3;
    }
  glGenBuffers (1, &d->index_buffer);
  glBindBuffer (GL_ELEMENT_ARRAY_BUFFER, d->index_buffer);
  glBufferData (GL_ELEMENT_ARRAY_BUFFER, MAX_BATCH_QUADS * 6 * sizeof (guint16), indices, GL_STATIC_DRAW);
  g_free (indices);
  glGenBuffers (1, &d->vertex_buffer);
  glGetIntegerv (GL_MAX_TEXTURE_SIZE, &d->max_texture_size);

  d->glyphs = g_hash_table_new_full (glyph_hash, glyph_equal, glyph_free, NULL);
  d->patches = g_hash_table_new_full (patch_hash, patch_equal, g_free, NULL);
  d->nodes = g_hash_table_new_full (cached_node_hash, cached_node_equal, cached_node_free, NULL);
  d->garbage = g_array_new (FALSE, FALSE, sizeof (guint));
  g_mutex_init (&d->lock);
  d->atlas = create_texture (ATLAS_SIZE, ATLAS_SIZE, NULL);
  driver_reset_atlas (d);

  g_object_set_data (G_OBJECT (display), "gsk-es2-driver", d);

  return d;
}

/* Drop what has not been used for a while */
static void
driver_collect (Driver *d)
{
  GHashTableIter iter;
  gpointer key;

  d->frame++;

  g_mutex_lock (&d->lock);
  if (d->garbage->len)
    {
      glDeleteTextures (d->garbage->len, (guint *) d->garbage->data);
      g_array_set_size (d->garbage, 0);
    }
  g_mutex_unlock (&d->lock);

  if (d->frame % 32)
    return;

  g_hash_table_iter_init (&iter, d->nodes);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    {
      CachedNode *c = key;

      if (c->texture && c->used + CACHE_FRAMES < d->frame)
        g_hash_table_iter_remove (&iter);
    }
}

/* }}} */
/* {{{ Batches */

static void
flush (GskEs2Renderer *self)
{
  Driver *d = self->driver;
  int program = -1, blend = -1;
  guint texture = 0, i;

  if (self->n_quads == 0)
    return;

  glBindBuffer (GL_ELEMENT_ARRAY_BUFFER, d->index_buffer);
  glBindBuffer (GL_ARRAY_BUFFER, d->vertex_buffer);
  glBufferData (GL_ARRAY_BUFFER, self->n_quads * 4 * sizeof (Vertex), self->vertices, GL_STREAM_DRAW);
  glEnableVertexAttribArray (0);
  glEnableVertexAttribArray (1);
  glEnableVertexAttribArray (2);
  glActiveTexture (GL_TEXTURE0);

  for (i = 0; i < self->batches->len; i++)
    {
      const Batch *b = &g_array_index (self->batches, Batch, i);
      const char *base = (const char *) 0 + (gsize) b->first * 4 * sizeof (Vertex);

      if (b->program != program)
        {
          program = b->program;
          glUseProgram (d->programs[program]);
          glUniform4fv (d->u_projection[program], 1, self->projection);
        }
      if (b->blend != blend)
        {
          blend = b->blend;
          if (blend)
            glEnable (GL_BLEND);
          else
            glDisable (GL_BLEND);
        }
      if (program != PROGRAM_SOLID && b->texture != texture)
        {
          texture = b->texture;
          glBindTexture (program >= PROGRAM_EXTERNAL ? GL_TEXTURE_EXTERNAL_OES : GL_TEXTURE_2D, texture);
        }

      glVertexAttribPointer (0, 2, GL_FLOAT, GL_FALSE, sizeof (Vertex), base);
      glVertexAttribPointer (1, 2, GL_FLOAT, GL_FALSE, sizeof (Vertex), base + 8);
      glVertexAttribPointer (2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof (Vertex), base + 16);
      glDrawElements (GL_TRIANGLES, b->n * 6, GL_UNSIGNED_SHORT, NULL);
    }

  self->n_quads = 0;
  g_array_set_size (self->batches, 0);
}

static void
push_quad (GskEs2Renderer *self,
           guint           program,
           guint           texture,
           gboolean        blend,
           const Box      *box,
           const Box      *uv,
           const guint32   colors[4])
{
  Batch *b = self->batches->len ? &g_array_index (self->batches, Batch, self->batches->len - 1) : NULL;
  Vertex *v;

  if (b == NULL || b->program != program || b->blend != blend ||
      (program != PROGRAM_SOLID && b->texture != texture) || b->n == MAX_BATCH_QUADS)
    {
      Batch batch = { self->n_quads, 0, texture, program, blend };

      g_array_append_val (self->batches, batch);
      b = &g_array_index (self->batches, Batch, self->batches->len - 1);
    }

  if (self->n_quads == self->max_quads)
    {
      self->max_quads = MAX (1024, self->max_quads * 2);
      self->vertices = g_renew (Vertex, self->vertices, self->max_quads * 4);
    }

  v = self->vertices + self->n_quads * 4;
  v[0] = (Vertex) { box->x0, box->y0, uv->x0, uv->y0, colors[0] };
  v[1] = (Vertex) { box->x1, box->y0, uv->x1, uv->y0, colors[1] };
  v[2] = (Vertex) { box->x0, box->y1, uv->x0, uv->y1, colors[2] };
  v[3] = (Vertex) { box->x1, box->y1, uv->x1, uv->y1, colors[3] };
  if (self->turn)
    {
      int i;

      for (i = 0; i < 4; i++)
        {
          float a = self->turn & TURN_SWAP ? v[i].v : v[i].u;
          float c = self->turn & TURN_SWAP ? v[i].u : v[i].v;

          v[i].u = self->turn & TURN_FLIP_U ? 1.f - a : a;
          v[i].v = self->turn & TURN_FLIP_V ? 1.f - c : c;
        }
    }
  self->n_quads++;
  b->n++;
}

static inline guint32
pack_color (const float c[4], float opacity)
{
  float a = CLAMP (c[3], 0.f, 1.f) * opacity;

  return (guint32) (CLAMP (c[0], 0.f, 1.f) * a * 255.f + .5f) |
         (guint32) (CLAMP (c[1], 0.f, 1.f) * a * 255.f + .5f) << 8 |
         (guint32) (CLAMP (c[2], 0.f, 1.f) * a * 255.f + .5f) << 16 |
         (guint32) (a * 255.f + .5f) << 24;
}

static inline guint32
mix_colors (guint32 a, guint32 b, float t)
{
  guint f = CLAMP (t, 0.f, 1.f) * 256.f, g = 256 - f;

  if (a == b)
    return a;

  return ((((a & 0xff00ff) * g + (b & 0xff00ff) * f) >> 8) & 0xff00ff) |
         ((((a >> 8) & 0xff00ff) * g + ((b >> 8) & 0xff00ff) * f) & 0xff00ff00);
}

/* Cut a quad to @clip, which has to overlap it */
static void
cut_quad (Box *box, Box *uv, guint32 colors[4], const Box *clip)
{
  float w = box->x1 - box->x0, h = box->y1 - box->y0;
  Box n = { MAX (box->x0, clip->x0), MAX (box->y0, clip->y0), MIN (box->x1, clip->x1), MIN (box->y1, clip->y1) };
  float l, t, r, b, uw, vh;

  if (n.x0 == box->x0 && n.y0 == box->y0 && n.x1 == box->x1 && n.y1 == box->y1)
    return;

  l = (n.x0 - box->x0) / w;
  r = (n.x1 - box->x0) / w;
  t = (n.y0 - box->y0) / h;
  b = (n.y1 - box->y0) / h;
  uw = uv->x1 - uv->x0;
  vh = uv->y1 - uv->y0;
  *uv = (Box) { uv->x0 + uw * l, uv->y0 + vh * t, uv->x0 + uw * r, uv->y0 + vh * b };
  *box = n;

  if (colors[0] != colors[1] || colors[0] != colors[2] || colors[0] != colors[3])
    {
      guint32 tl = colors[0], tr = colors[1], bl = colors[2], br = colors[3];

      colors[0] = mix_colors (mix_colors (tl, tr, l), mix_colors (bl, br, l), t);
      colors[1] = mix_colors (mix_colors (tl, tr, r), mix_colors (bl, br, r), t);
      colors[2] = mix_colors (mix_colors (tl, tr, l), mix_colors (bl, br, l), b);
      colors[3] = mix_colors (mix_colors (tl, tr, r), mix_colors (bl, br, r), b);
    }
}

static void
push_cut (GskEs2Renderer *self, guint program, guint texture, gboolean blend,
          const Box *box, const Box *uv, const guint32 colors[4],
          float x0, float y0, float x1, float y1, float alpha)
{
  Box b = *box, u = *uv, c = { x0, y0, x1, y1 };
  guint32 col[4] = { colors[0], colors[1], colors[2], colors[3] };
  guint i;

  if (x0 >= box->x1 || y0 >= box->y1 || x1 <= box->x0 || y1 <= box->y0 || x0 >= x1 || y0 >= y1)
    return;

  cut_quad (&b, &u, col, &c);
  if (alpha < 1.f)
    {
      for (i = 0; i < 4; i++)
        col[i] = mix_colors (0, col[i], alpha);
      blend = TRUE;
    }
  push_quad (self, program, texture, blend, &b, &u, col);
}

/* How far a circle with radius @r is from the edge, @d below the top */
static inline float
corner_inset (float r, float d)
{
  float y = r - d;

  return y <= 0 ? 0 : r - sqrtf (MAX (0.f, r * r - y * y));
}

static void
draw_quad (GskEs2Renderer *self, const State *st, guint program, guint texture,
           gboolean blend, Box box, Box uv, const guint32 colors_in[4])
{
  const Clip *clip = &st->clip;
  guint32 colors[4] = { colors_in[0], colors_in[1], colors_in[2], colors_in[3] };
  const Box *r = &clip->round;
  float top, bottom, y;

  if (box.x0 >= clip->box.x1 || box.y0 >= clip->box.y1 ||
      box.x1 <= clip->box.x0 || box.y1 <= clip->box.y0 ||
      box.x0 >= box.x1 || box.y0 >= box.y1)
    return;

  cut_quad (&box, &uv, colors, &clip->box);

  if (!clip->rounded)
    {
      push_quad (self, program, texture, blend, &box, &uv, colors);
      return;
    }

  top = MAX (clip->radius[0], clip->radius[1]);
  bottom = MAX (clip->radius[2], clip->radius[3]);
  if ((box.y0 >= r->y0 + top && box.y1 <= r->y1 - bottom) ||
      (box.x0 >= r->x0 + MAX (clip->radius[0], clip->radius[3]) &&
       box.x1 <= r->x1 - MAX (clip->radius[1], clip->radius[2])))
    {
      push_quad (self, program, texture, blend, &box, &uv, colors);
      return;
    }

  /* Near a corner: draw it in rows, with a soft pixel at both ends */
  push_cut (self, program, texture, blend, &box, &uv, colors,
            box.x0, r->y0 + top, box.x1, r->y1 - bottom, 1.f);
  for (y = floorf (MAX (box.y0, r->y0)); y < MIN (box.y1, r->y1); y += 1.f)
    {
      float left, right, li, ri;

      if (y >= r->y0 + top && y < r->y1 - bottom)
        {
          y = MAX (y, ceilf (r->y1 - bottom) - 1.f);
          continue;
        }

      if (y < r->y0 + top)
        {
          left = corner_inset (clip->radius[0], y + .5f - r->y0);
          right = corner_inset (clip->radius[1], y + .5f - r->y0);
        }
      else
        {
          left = corner_inset (clip->radius[3], r->y1 - y - .5f);
          right = corner_inset (clip->radius[2], r->y1 - y - .5f);
        }
      left = r->x0 + left;
      right = r->x1 - right;
      li = ceilf (left);
      ri = floorf (right);
      if (li - left > .06f)
        push_cut (self, program, texture, blend, &box, &uv, colors, li - 1.f, y, li, y + 1.f, li - left);
      push_cut (self, program, texture, blend, &box, &uv, colors, li, y, ri, y + 1.f, 1.f);
      if (right - ri > .06f)
        push_cut (self, program, texture, blend, &box, &uv, colors, ri, y, ri + 1.f, y + 1.f, right - ri);
    }
}

static void
draw_solid (GskEs2Renderer *self, const State *st, Box box, guint32 color)
{
  const guint32 colors[4] = { color, color, color, color };
  const Batch *last = self->batches->len ? &g_array_index (self->batches, Batch, self->batches->len - 1) : NULL;
  gboolean blend = color >> 24 != 0xff;

  if (color >> 24 == 0)
    return;

  /* Stay in the batch if possible, but do not blend large areas for that */
  if (last && last->program == PROGRAM_TEXTURE && last->texture == self->driver->atlas &&
      (box.x1 - box.x0) * (box.y1 - box.y0) < SMALL_QUAD)
    {
      const float t = 2.f / ATLAS_SIZE;

      draw_quad (self, st, PROGRAM_TEXTURE, last->texture, TRUE, box, (Box) { t, t, t, t }, colors);
      return;
    }

  draw_quad (self, st, PROGRAM_SOLID, 0, blend, box, (Box) { 0, 0, 0, 0 }, colors);
}

/* }}} */
/* {{{ Atlas */

static gboolean
atlas_add (GskEs2Renderer *self, int width, int height, const guint32 *pixels, AtlasItem *item)
{
  Driver *d = self->driver;

  if (width > ATLAS_MAX_ITEM || height > ATLAS_MAX_ITEM)
    return FALSE;

  if (d->shelf_x + width + 1 > ATLAS_SIZE)
    {
      d->shelf_y += d->shelf_h;
      d->shelf_x = 0;
      d->shelf_h = 0;
    }
  if (d->shelf_y + height + 1 > ATLAS_SIZE)
    {
      /* Full: finish what uses it, and start over */
      flush (self);
      driver_reset_atlas (d);
      if (d->shelf_x + width + 1 > ATLAS_SIZE)
        return FALSE;
    }

  item->x = d->shelf_x;
  item->y = d->shelf_y;
  item->w = width;
  item->h = height;
  d->shelf_x += width + 1;
  d->shelf_h = MAX (d->shelf_h, height + 1);

  glActiveTexture (GL_TEXTURE0);
  glBindTexture (GL_TEXTURE_2D, d->atlas);
  glPixelStorei (GL_UNPACK_ALIGNMENT, 4);
  glTexSubImage2D (GL_TEXTURE_2D, 0, item->x, item->y, width, height, GL_BGRA_EXT, GL_UNSIGNED_BYTE, pixels);

  return TRUE;
}

static inline Box
atlas_uv (const AtlasItem *i)
{
  const float s = 1.f / ATLAS_SIZE;

  return (Box) { i->x * s, i->y * s, (i->x + i->w) * s, (i->y + i->h) * s };
}

enum { PATCH_DISC, PATCH_RING, PATCH_SHADOW };

/* The top left corner of a disc, a ring or a shadow */
static gboolean
get_patch (GskEs2Renderer *self, guint kind, guint radius, guint param, AtlasItem *item)
{
  Patch lookup = { .key = { kind, radius, param, 0 } }, *patch;
  guint32 *pixels;
  guint size, x, y;
  float k = 1.f;

  patch = g_hash_table_lookup (self->driver->patches, &lookup);
  if (patch)
    {
      *item = patch->item;
      return TRUE;
    }

  size = kind == PATCH_SHADOW ? radius + 2 * param : radius;
  if (size > 128)
    {
      k = size / 128.f;
      size = 128;
    }
  if (size == 0)
    return FALSE;

  pixels = g_new (guint32, size * size);
  for (y = 0; y < size; y++)
    for (x = 0; x < size; x++)
      {
        float px = (x + .5f) * k, py = (y + .5f) * k, a;

        if (kind == PATCH_SHADOW)
          {
            float qx = param + radius - px, qy = param + radius - py, dist;

            dist = hypotf (MAX (qx, 0), MAX (qy, 0)) + MIN (MAX (qx, qy), 0) - radius;
            a = .5f * erfcf (dist / (param * .5f * (float) G_SQRT2));
          }
        else
          {
            float dist = hypotf (radius - px, radius - py);

            a = CLAMP (radius - dist + .5f, 0.f, 1.f);
            if (kind == PATCH_RING)
              a -= CLAMP ((float) radius - param / 2.f - dist + .5f, 0.f, 1.f);
          }
        pixels[y * size + x] = (guint32) (CLAMP (a, 0.f, 1.f) * 255.f + .5f) * 0x01010101u;
      }

  if (atlas_add (self, size, size, pixels, item))
    {
      patch = g_memdup2 (&lookup, sizeof (lookup));
      patch->item = *item;
      g_hash_table_add (self->driver->patches, patch);
      g_free (pixels);
      return TRUE;
    }

  g_free (pixels);
  return FALSE;
}

/* Draw a patch in corner @i, which goes clockwise from the top left */
static void
draw_corner (GskEs2Renderer *self, const State *st, const AtlasItem *item,
             const Box *box, float size_x, float size_y, int i, guint32 color)
{
  const guint32 colors[4] = { color, color, color, color };
  gboolean right = i == 1 || i == 2, bottom = i >= 2;
  Box uv = atlas_uv (item), b;

  b.x0 = right ? box->x1 - size_x : box->x0;
  b.y0 = bottom ? box->y1 - size_y : box->y0;
  b.x1 = b.x0 + size_x;
  b.y1 = b.y0 + size_y;
  if (right)
    uv = (Box) { uv.x1, uv.y0, uv.x0, uv.y1 };
  if (bottom)
    uv = (Box) { uv.x0, uv.y1, uv.x1, uv.y0 };

  draw_quad (self, st, PROGRAM_TEXTURE, self->driver->atlas, TRUE, b, uv, colors);
}

/* }}} */
/* {{{ Shapes */

static inline float
snap (float v)
{
  return floorf (v + .5f);
}

static inline Box
to_device (const State *st, const graphene_rect_t *r)
{
  return (Box) { snap (r->origin.x * st->sx + st->dx),
                 snap (r->origin.y * st->sy + st->dy),
                 snap ((r->origin.x + r->size.width) * st->sx + st->dx),
                 snap ((r->origin.y + r->size.height) * st->sy + st->dy) };
}

static void
radii_to_device (const State *st, const GskRoundedRect *r, const Box *box, float radius[4])
{
  float limit = floorf (MIN (box->x1 - box->x0, box->y1 - box->y0) / 2.f);
  int i;

  for (i = 0; i < 4; i++)
    radius[i] = CLAMP (snap ((r->corner[i].width * st->sx + r->corner[i].height * st->sy) / 2.f), 0.f, MAX (limit, 0.f));
}

static inline gboolean
is_visible (const State *st, const Box *b)
{
  return b->x0 < st->clip.box.x1 && b->y0 < st->clip.box.y1 && b->x1 > st->clip.box.x0 && b->y1 > st->clip.box.y0;
}

static void
fill_rounded (GskEs2Renderer *self, const State *st, const Box *b, const float r[4], guint32 color)
{
  float top = MAX (r[0], r[1]), bottom = MAX (r[2], r[3]);
  AtlasItem item;
  int i;

  if (color >> 24 == 0 || b->x0 >= b->x1 || b->y0 >= b->y1)
    return;

  /* The large part first, as it does not need the atlas */
  draw_solid (self, st, (Box) { b->x0, b->y0 + top, b->x1, b->y1 - bottom }, color);
  if (top > 0)
    draw_solid (self, st, (Box) { b->x0 + r[0], b->y0, b->x1 - r[1], b->y0 + top }, color);
  if (bottom > 0)
    draw_solid (self, st, (Box) { b->x0 + r[3], b->y1 - bottom, b->x1 - r[2], b->y1 }, color);
  if (r[0] < top)
    draw_solid (self, st, (Box) { b->x0, b->y0 + r[0], b->x0 + r[0], b->y0 + top }, color);
  if (r[1] < top)
    draw_solid (self, st, (Box) { b->x1 - r[1], b->y0 + r[1], b->x1, b->y0 + top }, color);
  if (r[2] < bottom)
    draw_solid (self, st, (Box) { b->x1 - r[2], b->y1 - bottom, b->x1, b->y1 - r[2] }, color);
  if (r[3] < bottom)
    draw_solid (self, st, (Box) { b->x0, b->y1 - bottom, b->x0 + r[3], b->y1 - r[3] }, color);

  for (i = 0; i < 4; i++)
    if (r[i] > 0 && get_patch (self, PATCH_DISC, r[i], 0, &item))
      draw_corner (self, st, &item, b, r[i], r[i], i, color);
}

/* A frame inside of @b, with widths clockwise from the top */
static void
draw_frame (GskEs2Renderer *self, const State *st, const Box *b, const float radius[4],
            const float w[4], const guint32 colors[4])
{
  float r[4];
  AtlasItem item;
  int i;

  for (i = 0; i < 4; i++)
    {
      /* The sides that meet at this corner */
      int a = i == 0 ? 3 : i - 1;

      r[i] = w[a] > 0 && w[i] > 0 ? radius[i] : 0;
    }

  if (w[0] > 0)
    draw_solid (self, st, (Box) { b->x0 + r[0], b->y0, b->x1 - r[1], b->y0 + w[0] }, colors[0]);
  if (w[2] > 0)
    draw_solid (self, st, (Box) { b->x0 + r[3], b->y1 - w[2], b->x1 - r[2], b->y1 }, colors[2]);
  if (w[3] > 0)
    draw_solid (self, st, (Box) { b->x0, b->y0 + MAX (r[0], w[0]), b->x0 + w[3], b->y1 - MAX (r[3], w[2]) }, colors[3]);
  if (w[1] > 0)
    draw_solid (self, st, (Box) { b->x1 - w[1], b->y0 + MAX (r[1], w[0]), b->x1, b->y1 - MAX (r[2], w[2]) }, colors[1]);

  for (i = 0; i < 4; i++)
    if (r[i] > 0)
      {
        guint32 color = colors[i == 0 || i == 1 ? 0 : 2];
        float width = MIN (r[i], MAX (w[i], w[i == 0 ? 3 : i - 1]));

        if (color >> 24 && get_patch (self, PATCH_RING, r[i], width * 2, &item))
          draw_corner (self, st, &item, b, r[i], r[i], i, color);
      }
}

static float
line_width (float w, float scale)
{
  return w <= 0 ? 0 : MAX (1.f, snap (w * scale));
}

static void
get_color (const GdkColor *color, float out[4])
{
  gdk_color_to_float (color, GDK_COLOR_STATE_SRGB, out);
}

static void
draw_border (GskEs2Renderer *self, const State *st, GskRenderNode *node)
{
  const GskRoundedRect *outline = gsk_border_node_get_outline (node);
  const GdkColor *gc = gsk_border_node_get_gdk_colors (node);
  const float *widths = gsk_border_node_get_widths (node);
  Box b = to_device (st, &outline->bounds);
  float radius[4], w[4], c[4];
  guint32 colors[4];
  int i;

  radii_to_device (st, outline, &b, radius);
  for (i = 0; i < 4; i++)
    {
      w[i] = line_width (widths[i], i % 2 ? st->sx : st->sy);
      get_color (&gc[i], c);
      colors[i] = pack_color (c, st->opacity);
    }
  draw_frame (self, st, &b, radius, w, colors);
}

static void
draw_inset_shadow (GskEs2Renderer *self, const State *st, GskRenderNode *node)
{
  const GskRoundedRect *outline = gsk_inset_shadow_node_get_outline (node);
  const graphene_point_t *offset = gsk_inset_shadow_node_get_offset (node);
  float spread = gsk_inset_shadow_node_get_spread (node);
  float blur = gsk_inset_shadow_node_get_blur_radius (node);
  Box b = to_device (st, &outline->bounds);
  float radius[4], w[4], c[4], opacity = st->opacity;
  guint32 color;

  radii_to_device (st, outline, &b, radius);
  get_color (gsk_inset_shadow_node_get_gdk_color (node), c);
  if (blur > 0)
    {
      spread += blur / 2.f;
      opacity *= .5f;
    }
  w[0] = line_width (spread + offset->y, st->sy);
  w[1] = line_width (spread - offset->x, st->sx);
  w[2] = line_width (spread - offset->y, st->sy);
  w[3] = line_width (spread + offset->x, st->sx);
  color = pack_color (c, opacity);

  draw_frame (self, st, &b, radius, w, (guint32[4]) { color, color, color, color });
}

static void
draw_outset_shadow (GskEs2Renderer *self, const State *st, GskRenderNode *node)
{
  const GskRoundedRect *outline = gsk_outset_shadow_node_get_outline (node);
  const graphene_point_t *offset = gsk_outset_shadow_node_get_offset (node);
  float spread = snap (gsk_outset_shadow_node_get_spread (node) * st->sx);
  float extent = ceilf (gsk_outset_shadow_node_get_blur_radius (node) * st->sx);
  float dx = snap (offset->x * st->sx), dy = snap (offset->y * st->sy);
  Box o = to_device (st, &outline->bounds), b;
  float radius[4], c[4], r, size, sx, sy;
  AtlasItem item;
  guint32 color;
  int i;

  radii_to_device (st, outline, &o, radius);
  get_color (gsk_outset_shadow_node_get_gdk_color (node), c);
  color = pack_color (c, st->opacity);
  if (color >> 24 == 0)
    return;

  b = (Box) { o.x0 - spread + dx, o.y0 - spread + dy, o.x1 + spread + dx, o.y1 + spread + dy };

  if (extent == 0)
    {
      for (i = 0; i < 4; i++)
        radius[i] = radius[i] > 0 ? MAX (0.f, radius[i] + spread) : 0;

      if (dx == 0 && dy == 0)
        {
          if (spread > 0)
            draw_frame (self, st, &b, radius, (float[4]) { spread, spread, spread, spread },
                        (guint32[4]) { color, color, color, color });
          return;
        }

      /* Only what sticks out */
      draw_solid (self, st, (Box) { b.x0 + radius[0], b.y0, b.x1 - radius[1], o.y0 }, color);
      draw_solid (self, st, (Box) { b.x0 + radius[3], o.y1, b.x1 - radius[2], b.y1 }, color);
      draw_solid (self, st, (Box) { b.x0, b.y0 + radius[0], o.x0, b.y1 - radius[3] }, color);
      draw_solid (self, st, (Box) { o.x1, b.y0 + radius[1], b.x1, b.y1 - radius[2] }, color);
      return;
    }

  /* One corner for all four, and its last row and column for the sides */
  r = MAX (0.f, MAX (MAX (radius[0], radius[1]), MAX (radius[2], radius[3])) + spread);
  b = (Box) { b.x0 - extent, b.y0 - extent, b.x1 + extent, b.y1 + extent };
  if (!is_visible (st, &b) || !get_patch (self, PATCH_SHADOW, r, extent, &item))
    return;
  size = r + 2 * extent;
  sx = MIN (size, floorf ((b.x1 - b.x0) / 2.f));
  sy = MIN (size, floorf ((b.y1 - b.y0) / 2.f));
  for (i = 0; i < 4; i++)
    draw_corner (self, st, &item, &b, sx, sy, i, color);

  {
    const guint32 colors[4] = { color, color, color, color };
    const guint atlas = self->driver->atlas;
    Box uv = atlas_uv (&item);
    float u = uv.x1 - .5f / ATLAS_SIZE, v = uv.y1 - .5f / ATLAS_SIZE;

    draw_quad (self, st, PROGRAM_TEXTURE, atlas, TRUE, (Box) { b.x0 + sx, b.y0, b.x1 - sx, b.y0 + sy }, (Box) { u, uv.y0, u, uv.y1 }, colors);
    draw_quad (self, st, PROGRAM_TEXTURE, atlas, TRUE, (Box) { b.x0 + sx, b.y1 - sy, b.x1 - sx, b.y1 }, (Box) { u, uv.y1, u, uv.y0 }, colors);
    draw_quad (self, st, PROGRAM_TEXTURE, atlas, TRUE, (Box) { b.x0, b.y0 + sy, b.x0 + sx, b.y1 - sy }, (Box) { uv.x0, v, uv.x1, v }, colors);
    draw_quad (self, st, PROGRAM_TEXTURE, atlas, TRUE, (Box) { b.x1 - sx, b.y0 + sy, b.x1, b.y1 - sy }, (Box) { uv.x1, v, uv.x0, v }, colors);
  }
}

static guint32
gradient_color (const GskColorStop *stops, gsize n, float t, float opacity)
{
  gsize i;

  if (t <= stops[0].offset)
    return pack_color ((const float *) &stops[0].color, opacity);
  for (i = 1; i < n; i++)
    if (t < stops[i].offset)
      return mix_colors (pack_color ((const float *) &stops[i - 1].color, opacity),
                         pack_color ((const float *) &stops[i].color, opacity),
                         (t - stops[i - 1].offset) / (stops[i].offset - stops[i - 1].offset));

  return pack_color ((const float *) &stops[n - 1].color, opacity);
}

static void
draw_linear_gradient (GskEs2Renderer *self, const State *st, GskRenderNode *node)
{
  const graphene_point_t *start = gsk_linear_gradient_node_get_start (node);
  const graphene_point_t *end = gsk_linear_gradient_node_get_end (node);
  gsize n, i, j;
  const GskColorStop *stops = gsk_linear_gradient_node_get_color_stops (node, &n);
  Box b = to_device (st, &node->bounds);
  float x = start->x * st->sx + st->dx, y = start->y * st->sy + st->dy;
  float vx = (end->x - start->x) * st->sx, vy = (end->y - start->y) * st->sy;
  float len = vx * vx + vy * vy;
  gboolean blend = st->opacity < 1.f || !gsk_render_node_is_fully_opaque (node);
  const Box uv = { 0, 0, 0, 0 };

  if (n == 0 || b.x0 >= b.x1 || b.y0 >= b.y1)
    return;
  if (n == 1 || len < .01f)
    {
      draw_solid (self, st, b, gradient_color (stops, n, 1.f, st->opacity));
      return;
    }

  if (fabsf (vx) < .01f || fabsf (vy) < .01f)
    {
      /* Up, down or sideways: one quad between two stops */
      gboolean vertical = fabsf (vx) < .01f;
      float v = vertical ? vy : vx, o = vertical ? y : x;
      float p0 = vertical ? b.y0 : b.x0, p1 = vertical ? b.y1 : b.x1, p = p0;

      for (i = 0; i <= n && p < p1; i++)
        {
          gsize k = v > 0 ? i : n - 1 - i;
          float q = i == n ? p1 : CLAMP (snap (o + stops[k].offset * v), p, p1);
          guint32 c0, c1;

          if (q <= p)
            continue;
          c0 = gradient_color (stops, n, (p - o) / v, st->opacity);
          c1 = gradient_color (stops, n, (q - o) / v, st->opacity);
          if (vertical)
            draw_quad (self, st, PROGRAM_SOLID, 0, blend, (Box) { b.x0, p, b.x1, q }, uv, (guint32[4]) { c0, c0, c1, c1 });
          else
            draw_quad (self, st, PROGRAM_SOLID, 0, blend, (Box) { p, b.y0, q, b.y1 }, uv, (guint32[4]) { c0, c1, c0, c1 });
          p = q;
        }
      return;
    }

#define GRID 8
#define COLOR_AT(px, py) gradient_color (stops, n, (((px) - x) * vx + ((py) - y) * vy) / len, st->opacity)
  for (j = 0; j < GRID; j++)
    for (i = 0; i < GRID; i++)
      {
        Box q = { snap (b.x0 + (b.x1 - b.x0) * i / GRID), snap (b.y0 + (b.y1 - b.y0) * j / GRID),
                  snap (b.x0 + (b.x1 - b.x0) * (i + 1) / GRID), snap (b.y0 + (b.y1 - b.y0) * (j + 1) / GRID) };

        if (is_visible (st, &q))
          draw_quad (self, st, PROGRAM_SOLID, 0, blend, q, uv,
                     (guint32[4]) { COLOR_AT (q.x0, q.y0), COLOR_AT (q.x1, q.y0), COLOR_AT (q.x0, q.y1), COLOR_AT (q.x1, q.y1) });
      }
}

/* }}} */
/* {{{ Images */

static const guint32 *
white (float opacity)
{
  static guint32 colors[4];

  colors[0] = colors[1] = colors[2] = colors[3] = (guint32) (opacity * 255.f + .5f) * 0x01010101u;

  return colors;
}

static cairo_surface_t *
paint_node (GskRenderNode *node, float sx, float sy, float x, float y, int width, int height)
{
  cairo_surface_t *surface = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, width, height);
  cairo_t *cr = cairo_create (surface);

  cairo_translate (cr, -x, -y);
  cairo_scale (cr, sx, sy);
  gsk_render_node_draw_with_color_state (node, cr, GDK_COLOR_STATE_SRGB);
  cairo_destroy (cr);
  cairo_surface_flush (surface);

  return surface;
}

/* Draw a node with cairo, and remember the result */
static void
draw_fallback (GskEs2Renderer *self, const State *st, GskRenderNode *node, gboolean changes)
{
  Driver *d = self->driver;
  const graphene_rect_t *r = &node->bounds;
  float x = snap (r->origin.x * st->sx + st->dx), y = snap (r->origin.y * st->sy + st->dy);
  int width = ceilf (r->size.width * st->sx), height = ceilf (r->size.height * st->sy);
  Box b = { x, y, x + width, y + height };
  CachedNode lookup = { .node = node, .sx = st->sx, .sy = st->sy }, *c;
  cairo_surface_t *surface;

  if (width <= 0 || height <= 0 || !is_visible (st, &b))
    return;

  if (width > MAX_CACHED_SIZE || height > MAX_CACHED_SIZE || width * height > MAX_CACHED_PIXELS)
    {
      /* Too large to keep: only draw what is needed now */
      Box v = { MAX (b.x0, floorf (st->clip.box.x0)), MAX (b.y0, floorf (st->clip.box.y0)),
                MIN (b.x1, ceilf (st->clip.box.x1)), MIN (b.y1, ceilf (st->clip.box.y1)) };
      guint texture;

      surface = paint_node (node, st->sx, st->sy, r->origin.x * st->sx + v.x0 - x, r->origin.y * st->sy + v.y0 - y,
                            v.x1 - v.x0, v.y1 - v.y0);
      texture = create_texture (v.x1 - v.x0, v.y1 - v.y0, cairo_image_surface_get_data (surface));
      cairo_surface_destroy (surface);
      draw_quad (self, st, PROGRAM_TEXTURE, texture, TRUE, v, (Box) { 0, 0, 1, 1 }, white (st->opacity));
      g_mutex_lock (&d->lock);
      g_array_append_val (d->garbage, texture);
      g_mutex_unlock (&d->lock);
      return;
    }

  c = g_hash_table_lookup (d->nodes, &lookup);
  if (c == NULL)
    {
      GSK_DEBUG (FALLBACK, "Drawing %s with cairo, %d x %d", g_type_name_from_instance ((GTypeInstance *) node), width, height);

      surface = paint_node (node, st->sx, st->sy, r->origin.x * st->sx, r->origin.y * st->sy, width, height);
      c = g_memdup2 (&lookup, sizeof (lookup));
      c->width = width;
      c->height = height;
      if (changes || width > 64 || height > 64 ||
          !atlas_add (self, width, height, (const guint32 *) cairo_image_surface_get_data (surface), &c->item))
        c->texture = create_texture (width, height, cairo_image_surface_get_data (surface));
      gsk_render_node_ref (node);
      g_hash_table_add (d->nodes, c);
      cairo_surface_destroy (surface);
    }
  c->used = d->frame;

  if (c->texture)
    draw_quad (self, st, PROGRAM_TEXTURE, c->texture, TRUE, b, (Box) { 0, 0, 1, 1 }, white (st->opacity));
  else
    draw_quad (self, st, PROGRAM_TEXTURE, d->atlas, TRUE, b, atlas_uv (&c->item), white (st->opacity));
}

static void
texture_data_free (gpointer data)
{
  TextureData *t = data;

  /* This can be called from any thread, and without a context */
  g_mutex_lock (&t->driver->lock);
  g_array_append_val (t->driver->garbage, t->texture);
  g_mutex_unlock (&t->driver->lock);
  g_free (t);
}

/* Let the GPU read the buffer of a decoder. The buffer does not change as long
 * as the GdkTexture exists, so this happens once per picture. */
static guint
import_dmabuf (GskEs2Renderer *self, GdkTexture *texture, guint *program)
{
#if defined (HAVE_DMABUF) && defined (HAVE_EGL)
  Driver *d = self->driver;
  const GdkDmabuf *dmabuf = gdk_dmabuf_texture_get_dmabuf (GDK_DMABUF_TEXTURE (texture));
  const GdkCicp *cicp = gdk_color_state_get_cicp (gdk_texture_get_color_state (texture));
  GError *error = NULL;
  gboolean external = FALSE;
  GLenum target;
  guint id, p = PROGRAM_EXTERNAL;

  if (!d->has_external)
    return 0;

  if (gdk_memory_format_get_dmabuf_yuv_fourcc (gdk_texture_get_format (texture)) == dmabuf->fourcc && cicp)
    {
      gboolean is_601 = cicp->matrix_coefficients == 5 || cicp->matrix_coefficients == 6;

      if (cicp->range == GDK_CICP_RANGE_FULL)
        p = is_601 ? PROGRAM_EXTERNAL_FULL : PROGRAM_EXTERNAL_709_FULL;
      else
        p = is_601 ? PROGRAM_EXTERNAL : PROGRAM_EXTERNAL_709;
    }

  id = gdk_dmabuf_egl_import_dmabuf (self->context, texture->width, texture->height, dmabuf, 0, 0, &external);
  gdk_gl_context_make_current (self->context);
  if (id == 0)
    return 0;

  if (external && !driver_load_program (d, p, &error))
    {
      g_warning ("Cannot draw video with the GPU: %s", error->message);
      g_error_free (error);
      d->has_external = FALSE;
      glDeleteTextures (1, &id);
      return 0;
    }

  target = external ? GL_TEXTURE_EXTERNAL_OES : GL_TEXTURE_2D;
  glTexParameteri (target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri (target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri (target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri (target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  *program = external ? p : PROGRAM_TEXTURE;

  return id;
#else
  return 0;
#endif
}

static guint
get_texture (GskEs2Renderer *self, GdkTexture *texture, guint *program)
{
  TextureData *t;
  guint id = 0;
  guchar *data;
  int width = texture->width, height = texture->height;

  if (GDK_IS_GL_TEXTURE (texture) &&
      gdk_gl_context_is_shared (self->context, gdk_gl_texture_get_context (GDK_GL_TEXTURE (texture))))
    return gdk_gl_texture_get_id (GDK_GL_TEXTURE (texture));

  t = gdk_texture_get_render_data (texture, self->driver);
  if (t)
    {
      *program = t->program;
      return t->texture;
    }

  if (width > self->driver->max_texture_size || height > self->driver->max_texture_size)
    return 0;

  if (GDK_IS_DMABUF_TEXTURE (texture))
    id = import_dmabuf (self, texture, program);
  if (id == 0)
    {
      data = g_try_malloc_n (height, width * 4);
      if (data == NULL)
        return 0;
      gdk_texture_download (texture, data, width * 4);
      gdk_gl_context_make_current (self->context);
      id = create_texture (width, height, data);
      g_free (data);
    }
  t = g_new (TextureData, 1);
  t->driver = self->driver;
  t->texture = id;
  t->program = *program;
  if (!gdk_texture_set_render_data (texture, self->driver, t, texture_data_free))
    {
      /* Another renderer has it: use it for this frame */
      texture_data_free (t);
      return id;
    }

  return t->texture;
}

static void
draw_texture (GskEs2Renderer *self, const State *st, GskRenderNode *node, GdkTexture *texture)
{
  Box b = to_device (st, &node->bounds);
  float w = b.x1 - b.x0, h = b.y1 - b.y0;
  gboolean blend = st->opacity < 1.f || gdk_memory_format_alpha (gdk_texture_get_format (texture)) != GDK_MEMORY_ALPHA_OPAQUE;
  guint id = 0, program = PROGRAM_TEXTURE;

  if (!is_visible (st, &b))
    return;

  /* There are no mipmaps, so let cairo make small versions */
  if (GDK_IS_GL_TEXTURE (texture) || GDK_IS_DMABUF_TEXTURE (texture) || (texture->width < w * 1.8f && texture->height < h * 1.8f) ||
      w * h > MAX_CACHED_PIXELS)
    id = get_texture (self, texture, &program);
  if (id == 0)
    {
      draw_fallback (self, st, node, FALSE);
      return;
    }

  draw_quad (self, st, program, id, blend, b, (Box) { 0, 0, 1, 1 }, white (st->opacity));
}

/* A transform that keeps rectangles upright: x' = xx * x + xy * y + dx, and so on */
typedef struct { float xx, xy, yx, yy, dx, dy; } Turn;

static gboolean
can_turn (GskEs2Renderer *self, GskRenderNode *node)
{
  GdkTexture *texture;
  guint i;

  switch ((int) gsk_render_node_get_node_type (node))
    {
    case GSK_TEXTURE_NODE:
    case GSK_TEXTURE_SCALE_NODE:
      texture = gsk_render_node_get_node_type (node) == GSK_TEXTURE_NODE ? gsk_texture_node_get_texture (node)
                                                                         : gsk_texture_scale_node_get_texture (node);
      return texture->width <= self->driver->max_texture_size && texture->height <= self->driver->max_texture_size;

    case GSK_TRANSFORM_NODE:
      return gsk_transform_get_fine_category (gsk_transform_node_get_transform (node)) >= GSK_FINE_TRANSFORM_CATEGORY_2D_DIHEDRAL &&
             can_turn (self, gsk_transform_node_get_child (node));

    case GSK_OPACITY_NODE:
      return can_turn (self, gsk_opacity_node_get_child (node));

    case GSK_CONTAINER_NODE:
      if (gsk_container_node_get_n_children (node) > 8)
        return FALSE;
      for (i = 0; i < gsk_container_node_get_n_children (node); i++)
        {
          if (!can_turn (self, gsk_container_node_get_child (node, i)))
            return FALSE;
        }
      return TRUE;

    default:
      return FALSE;
    }
}

static void
draw_turned_texture (GskEs2Renderer *self, const State *st, const Turn *t, GskRenderNode *node, GdkTexture *texture)
{
  const graphene_rect_t *r = &node->bounds;
  float x0 = r->origin.x, y0 = r->origin.y, x1 = x0 + r->size.width, y1 = y0 + r->size.height;
  float ax = t->xx * x0 + t->xy * y0 + t->dx, ay = t->yx * x0 + t->yy * y0 + t->dy;
  float bx = t->xx * x1 + t->xy * y1 + t->dx, by = t->yx * x1 + t->yy * y1 + t->dy;
  graphene_rect_t bounds = GRAPHENE_RECT_INIT (MIN (ax, bx), MIN (ay, by), fabsf (bx - ax), fabsf (by - ay));
  Box b = to_device (st, &bounds);
  gboolean blend = st->opacity < 1.f || gdk_memory_format_alpha (gdk_texture_get_format (texture)) != GDK_MEMORY_ALPHA_OPAQUE;
  gboolean swap = fabsf (t->xy) > fabsf (t->xx);
  guint id, program = PROGRAM_TEXTURE;

  if (!is_visible (st, &b))
    return;

  id = get_texture (self, texture, &program);
  if (id == 0)
    return;

  self->turn = (swap ? TURN_SWAP : 0) |
               ((swap ? t->yx : t->xx) < 0 ? TURN_FLIP_U : 0) |
               ((swap ? t->xy : t->yy) < 0 ? TURN_FLIP_V : 0);
  draw_quad (self, st, program, id, blend, b, (Box) { 0, 0, 1, 1 }, white (st->opacity));
  self->turn = 0;
}

/* Draw what can_turn() accepts */
static void
draw_turned (GskEs2Renderer *self, const State *st, const Turn *t, GskRenderNode *node)
{
  guint i;

  switch ((int) gsk_render_node_get_node_type (node))
    {
    case GSK_TEXTURE_NODE:
      draw_turned_texture (self, st, t, node, gsk_texture_node_get_texture (node));
      return;

    case GSK_TEXTURE_SCALE_NODE:
      draw_turned_texture (self, st, t, node, gsk_texture_scale_node_get_texture (node));
      return;

    case GSK_TRANSFORM_NODE:
      {
        GskTransform *transform = gsk_transform_node_get_transform (node);
        graphene_point_t o, x, y;
        Turn m;

        gsk_transform_transform_point (transform, &GRAPHENE_POINT_INIT (0, 0), &o);
        gsk_transform_transform_point (transform, &GRAPHENE_POINT_INIT (1, 0), &x);
        gsk_transform_transform_point (transform, &GRAPHENE_POINT_INIT (0, 1), &y);
        x.x -= o.x; x.y -= o.y; y.x -= o.x; y.y -= o.y;
        m.xx = t->xx * x.x + t->xy * x.y;
        m.xy = t->xx * y.x + t->xy * y.y;
        m.yx = t->yx * x.x + t->yy * x.y;
        m.yy = t->yx * y.x + t->yy * y.y;
        m.dx = t->xx * o.x + t->xy * o.y + t->dx;
        m.dy = t->yx * o.x + t->yy * o.y + t->dy;
        draw_turned (self, st, &m, gsk_transform_node_get_child (node));
        return;
      }

    case GSK_OPACITY_NODE:
      {
        State s = *st;

        s.opacity *= gsk_opacity_node_get_opacity (node);
        if (s.opacity > 1.f / 255.f)
          draw_turned (self, &s, t, gsk_opacity_node_get_child (node));
        return;
      }

    case GSK_CONTAINER_NODE:
      for (i = 0; i < gsk_container_node_get_n_children (node); i++)
        draw_turned (self, st, t, gsk_container_node_get_child (node, i));
      return;

    default:
      g_assert_not_reached ();
    }
}

/* }}} */
/* {{{ Text */

static gboolean
get_glyph (GskEs2Renderer *self, PangoFont *font, PangoGlyph glyph, float scale, guint phase, gboolean is_color, AtlasItem *item)
{
  Glyph lookup = { font, glyph, scale, phase, { 0, } }, *g;
  PangoRectangle ink;
  PangoFont *scaled;
  cairo_surface_t *surface;
  cairo_t *cr;
  float sub = phase / 4.f;
  int x0, y0, width, height;

  g = g_hash_table_lookup (self->driver->glyphs, &lookup);
  if (g)
    {
      *item = g->item;
      return TRUE;
    }

  scaled = gsk_reload_font (font, scale, CAIRO_HINT_METRICS_DEFAULT, CAIRO_HINT_STYLE_DEFAULT, CAIRO_ANTIALIAS_GRAY);
  pango_font_get_glyph_extents (scaled, glyph, &ink, NULL);
  x0 = floorf (ink.x / (float) PANGO_SCALE + sub) - 1;
  y0 = floorf (ink.y / (float) PANGO_SCALE) - 1;
  width = ceilf ((ink.x + ink.width) / (float) PANGO_SCALE + sub) + 1 - x0;
  height = ceilf ((ink.y + ink.height) / (float) PANGO_SCALE) + 1 - y0;

  if (ink.width <= 0 || ink.height <= 0)
    {
      lookup.item.empty = TRUE;
    }
  else
    {
      gboolean ok;

      if (width > ATLAS_MAX_ITEM || height > ATLAS_MAX_ITEM)
        {
          g_object_unref (scaled);
          return FALSE;
        }

      surface = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, width, height);
      cr = cairo_create (surface);
      cairo_set_source_rgba (cr, 1, 1, 1, 1);
      cairo_move_to (cr, sub - x0, -y0);
      pango_cairo_show_glyph_string (cr, scaled, &(PangoGlyphString) {
                                       .num_glyphs = 1,
                                       .glyphs = (PangoGlyphInfo[1]) { {
                                         .glyph = glyph,
                                         .geometry = { .width = glyph & PANGO_GLYPH_UNKNOWN_FLAG ? ink.width : 0 }
                                       } }
                                     });
      cairo_destroy (cr);
      cairo_surface_flush (surface);
      ok = atlas_add (self, width, height, (const guint32 *) cairo_image_surface_get_data (surface), &lookup.item);
      cairo_surface_destroy (surface);
      if (!ok)
        {
          g_object_unref (scaled);
          return FALSE;
        }
      lookup.item.ox = x0;
      lookup.item.oy = y0;
      lookup.item.is_color = is_color;
    }
  g_object_unref (scaled);

  g = g_memdup2 (&lookup, sizeof (lookup));
  g_object_ref (g->font);
  g_hash_table_add (self->driver->glyphs, g);
  *item = g->item;

  return TRUE;
}

static void
draw_text (GskEs2Renderer *self, const State *st, GskRenderNode *node)
{
  const graphene_point_t *offset = gsk_text_node_get_offset (node);
  PangoFont *font = gsk_text_node_get_font (node);
  guint n, i;
  const PangoGlyphInfo *glyphs = gsk_text_node_get_glyphs (node, &n);
  float x = offset->x * st->sx + st->dx, y = offset->y * st->sy + st->dy;
  const float px = st->sx / PANGO_SCALE, py = st->sy / PANGO_SCALE;
  float scale = MAX (st->sx, st->sy), c[4];
  guint32 colors[4], tint;

  if (fabsf (st->sx - st->sy) > .01f)
    {
      draw_fallback (self, st, node, TRUE);
      return;
    }

  if (st->shadow)
    memcpy (c, st->shadow_color, sizeof (c));
  else
    get_color (gsk_text_node_get_gdk_color (node), c);
  tint = pack_color (c, st->opacity);

  for (i = 0; i < n; i++)
    {
      float gx = x + glyphs[i].geometry.x_offset * px, gy = snap (y + glyphs[i].geometry.y_offset * py);
      float quarter = floorf (gx * 4.f + .5f), whole = floorf (quarter / 4.f);
      AtlasItem item;
      Box b;

      x += glyphs[i].geometry.width * px;
      if (glyphs[i].glyph == PANGO_GLYPH_EMPTY)
        continue;
      /* Most of a long line can be outside */
      if (gx > st->clip.box.x1 + 200.f || x < st->clip.box.x0 - 200.f)
        continue;
      if (!get_glyph (self, font, glyphs[i].glyph, scale, (guint) (quarter - whole * 4.f) & 3, glyphs[i].attr.is_color, &item))
        {
          draw_fallback (self, st, node, FALSE);
          return;
        }
      if (item.empty)
        continue;

      b.x0 = whole + item.ox;
      b.y0 = gy + item.oy;
      b.x1 = b.x0 + item.w;
      b.y1 = b.y0 + item.h;
      if (item.is_color && !st->shadow)
        memcpy (colors, white (st->opacity), sizeof (colors));
      else
        colors[0] = colors[1] = colors[2] = colors[3] = tint;
      draw_quad (self, st, PROGRAM_TEXTURE, self->driver->atlas, TRUE, b, atlas_uv (&item), colors);
    }
}

/* }}} */
/* {{{ Nodes */

static gboolean
intersect_clip (State *st, const Box *b)
{
  Box *c = &st->clip.box;

  *c = (Box) { MAX (c->x0, b->x0), MAX (c->y0, b->y0), MIN (c->x1, b->x1), MIN (c->y1, b->y1) };

  return c->x0 < c->x1 && c->y0 < c->y1;
}

static void
draw_rounded_clip (GskEs2Renderer *self, const State *st, GskRenderNode *node)
{
  const GskRoundedRect *clip = gsk_rounded_clip_node_get_clip (node);
  GskRenderNode *child = gsk_rounded_clip_node_get_child (node);
  Box b = to_device (st, &clip->bounds);
  float radius[4];
  State s = *st;

  radii_to_device (st, clip, &b, radius);

  /* The usual background of a widget */
  if (GSK_RENDER_NODE_TYPE (child) == GSK_COLOR_NODE)
    {
      Box c = to_device (st, &child->bounds);

      if (c.x0 <= b.x0 && c.y0 <= b.y0 && c.x1 >= b.x1 && c.y1 >= b.y1)
        {
          float color[4];

          if (st->shadow)
            return;
          get_color (gsk_color_node_get_gdk_color (child), color);
          fill_rounded (self, st, &b, radius, pack_color (color, st->opacity));
          return;
        }
    }

  if (!intersect_clip (&s, &b))
    return;
  if (radius[0] > 0 || radius[1] > 0 || radius[2] > 0 || radius[3] > 0)
    {
      s.clip.rounded = TRUE;
      s.clip.round = b;
      memcpy (s.clip.radius, radius, sizeof (radius));
    }
  draw_node (self, &s, child);
}

static void
draw_container (GskEs2Renderer *self, const State *st, GskRenderNode *node)
{
  guint n = gsk_container_node_get_n_children (node), i, first = 0;

  /* Skip what the last child that covers everything would hide */
  if (st->opacity >= 1.f && !st->clip.rounded)
    for (i = n; i-- > 1;)
      {
        GskRenderNode *child = gsk_container_node_get_child (node, i);

        if (gsk_render_node_is_fully_opaque (child))
          {
            Box b = to_device (st, &child->bounds);

            if (b.x0 <= st->clip.box.x0 && b.y0 <= st->clip.box.y0 && b.x1 >= st->clip.box.x1 && b.y1 >= st->clip.box.y1)
              {
                first = i;
                break;
              }
          }
      }

  for (i = first; i < n; i++)
    draw_node (self, st, gsk_container_node_get_child (node, i));
}

static void
draw_shadow (GskEs2Renderer *self, const State *st, GskRenderNode *node)
{
  GskRenderNode *child = gsk_shadow_node_get_child (node);
  gsize n = gsk_shadow_node_get_n_shadows (node), i;

  for (i = 0; i < n && !st->shadow; i++)
    {
      const GskShadow *shadow = gsk_shadow_node_get_shadow (node, i);
      State s = *st;

      s.shadow = TRUE;
      memcpy (s.shadow_color, &shadow->color, sizeof (s.shadow_color));
      s.dx += snap (shadow->dx * st->sx);
      s.dy += snap (shadow->dy * st->sy);
      /* There is no blur, so make up for it */
      if (shadow->radius > 1)
        s.opacity *= 1.f / shadow->radius;
      draw_node (self, &s, child);
    }
  draw_node (self, st, child);
}

static void
draw_node (GskEs2Renderer *self, const State *st, GskRenderNode *node)
{
  GskRenderNodeType type = GSK_RENDER_NODE_TYPE (node);
  const graphene_rect_t *r = &node->bounds;

  if (r->origin.x * st->sx + st->dx >= st->clip.box.x1 + 1.f ||
      r->origin.y * st->sy + st->dy >= st->clip.box.y1 + 1.f ||
      (r->origin.x + r->size.width) * st->sx + st->dx <= st->clip.box.x0 - 1.f ||
      (r->origin.y + r->size.height) * st->sy + st->dy <= st->clip.box.y0 - 1.f)
    return;

  /* These only pass things on */
  switch ((guint) type)
    {
    case GSK_CONTAINER_NODE:
      draw_container (self, st, node);
      return;

    case GSK_TRANSFORM_NODE:
      {
        GskTransform *transform = gsk_transform_node_get_transform (node);
        GskRenderNode *child = gsk_transform_node_get_child (node);
        float sx, sy, dx, dy;
        State s;

        if (gsk_transform_get_fine_category (transform) < GSK_FINE_TRANSFORM_CATEGORY_2D_AFFINE)
          {
            if (st->shadow)
              return;
            if (can_turn (self, node))
              draw_turned (self, st, &(Turn) { 1, 0, 0, 1, 0, 0 }, node);
            else
              draw_fallback (self, st, node, TRUE);
            return;
          }
        gsk_transform_to_affine (transform, &sx, &sy, &dx, &dy);
        if (sx <= 0 || sy <= 0)
          return;
        s = *st;
        s.dx += dx * st->sx;
        s.dy += dy * st->sy;
        s.sx *= sx;
        s.sy *= sy;
        draw_node (self, &s, child);
        return;
      }

    case GSK_OPACITY_NODE:
      {
        State s = *st;

        s.opacity *= gsk_opacity_node_get_opacity (node);
        if (s.opacity > 1.f / 255.f)
          draw_node (self, &s, gsk_opacity_node_get_child (node));
        return;
      }

    case GSK_CLIP_NODE:
      {
        State s = *st;
        Box b = to_device (st, gsk_clip_node_get_clip (node));

        if (intersect_clip (&s, &b))
          draw_node (self, &s, gsk_clip_node_get_child (node));
        return;
      }

    case GSK_ROUNDED_CLIP_NODE:
      draw_rounded_clip (self, st, node);
      return;

    case GSK_CROSS_FADE_NODE:
      {
        float p = gsk_cross_fade_node_get_progress (node);
        State s = *st;

        /* Keep the old one until late, so that the background does not shine through */
        s.opacity = st->opacity * MIN (1.f, 2.f - 2.f * p);
        if (s.opacity > 1.f / 255.f)
          draw_node (self, &s, gsk_cross_fade_node_get_start_child (node));
        s.opacity = st->opacity * MIN (1.f, 2.f * p);
        if (s.opacity > 1.f / 255.f)
          draw_node (self, &s, gsk_cross_fade_node_get_end_child (node));
        return;
      }

    case GSK_SHADOW_NODE:
      draw_shadow (self, st, node);
      return;

    case GSK_BLUR_NODE:
      draw_node (self, st, gsk_blur_node_get_child (node));
      return;

    case GSK_DEBUG_NODE:
      draw_node (self, st, gsk_debug_node_get_child (node));
      return;

    case GSK_SUBSURFACE_NODE:
      draw_node (self, st, gsk_subsurface_node_get_child (node));
      return;

    case GSK_ISOLATION_NODE:
      draw_node (self, st, gsk_isolation_node_get_child (node));
      return;

    case GSK_COPY_NODE:
      draw_node (self, st, gsk_copy_node_get_child (node));
      return;

    case GSK_PASTE_NODE:
      return;

    case GSK_TEXT_NODE:
      draw_text (self, st, node);
      return;

    default:
      break;
    }

  if (st->shadow)
    return;

  switch ((guint) type)
    {
    case GSK_COLOR_NODE:
      {
        float c[4];

        get_color (gsk_color_node_get_gdk_color (node), c);
        draw_solid (self, st, to_device (st, r), pack_color (c, st->opacity));
        return;
      }

    case GSK_BORDER_NODE:
      draw_border (self, st, node);
      return;

    case GSK_INSET_SHADOW_NODE:
      draw_inset_shadow (self, st, node);
      return;

    case GSK_OUTSET_SHADOW_NODE:
      draw_outset_shadow (self, st, node);
      return;

    case GSK_LINEAR_GRADIENT_NODE:
      draw_linear_gradient (self, st, node);
      return;

    case GSK_TEXTURE_NODE:
      draw_texture (self, st, node, gsk_texture_node_get_texture (node));
      return;

    case GSK_TEXTURE_SCALE_NODE:
      draw_texture (self, st, node, gsk_texture_scale_node_get_texture (node));
      return;

    default:
      draw_fallback (self, st, node, FALSE);
      return;
    }
}

/* }}} */
/* {{{ GskRenderer */

static gboolean
gsk_es2_renderer_realize (GskRenderer *renderer, GdkDisplay *display, GdkSurface *surface, gboolean attach, GError **error)
{
  GskEs2Renderer *self = (GskEs2Renderer *) renderer;

  if (!gdk_display_prepare_gl (display, error))
    return FALSE;

  self->context = gdk_gl_context_new (display, surface, surface != NULL);
  if (!gdk_gl_context_realize (self->context, error))
    goto fail;

  gdk_gl_context_make_current (self->context);
  if (!gdk_gl_context_get_use_es (self->context))
    {
      g_set_error_literal (error, GDK_GL_ERROR, GDK_GL_ERROR_NOT_AVAILABLE, "OpenGL ES is required");
      goto fail;
    }

  self->driver = driver_get (display, error);
  if (self->driver == NULL)
    goto fail;

  if (attach && !gdk_draw_context_attach (GDK_DRAW_CONTEXT (self->context), error))
    goto fail;

  return TRUE;

fail:
  gdk_gl_context_clear_current ();
  g_clear_object (&self->context);
  return FALSE;
}

static void
gsk_es2_renderer_unrealize (GskRenderer *renderer)
{
  GskEs2Renderer *self = (GskEs2Renderer *) renderer;

  gdk_draw_context_detach (GDK_DRAW_CONTEXT (self->context));
  gdk_gl_context_clear_current ();
  g_clear_object (&self->context);
  g_clear_pointer (&self->vertices, g_free);
  self->max_quads = self->n_quads = 0;
  self->driver = NULL;
}

static void
gsk_es2_renderer_render (GskRenderer *renderer, GskRenderNode *root, const cairo_region_t *region)
{
  GskEs2Renderer *self = (GskEs2Renderer *) renderer;
  GdkDrawContext *context = GDK_DRAW_CONTEXT (self->context);
  float scale = gdk_surface_get_scale (gdk_draw_context_get_surface (context));
  cairo_rectangle_int_t extents;
  guint width, height;
  State st = { 0, };
  int x0, y0, x1, y1;

  if (cairo_region_is_empty (region))
    {
      gdk_draw_context_empty_frame (context);
      return;
    }

  gdk_gl_context_make_current (self->context);
  driver_collect (self->driver);
  gdk_draw_context_begin_frame_full (context, NULL, root, region);
  gdk_gl_context_make_current (self->context);
  gdk_draw_context_get_buffer_size (context, &width, &height);
  cairo_region_get_extents (gdk_draw_context_get_render_region (context), &extents);

  x0 = CLAMP ((int) floorf (extents.x * scale), 0, (int) width);
  y0 = CLAMP ((int) floorf (extents.y * scale), 0, (int) height);
  x1 = CLAMP ((int) ceilf ((extents.x + extents.width) * scale), 0, (int) width);
  y1 = CLAMP ((int) ceilf ((extents.y + extents.height) * scale), 0, (int) height);

  glBindFramebuffer (GL_FRAMEBUFFER, 0);
  glViewport (0, 0, width, height);
  glScissor (x0, height - y1, x1 - x0, y1 - y0);
  if (x0 > 0 || y0 > 0 || x1 < (int) width || y1 < (int) height)
    glEnable (GL_SCISSOR_TEST);
  else
    glDisable (GL_SCISSOR_TEST);
  glBlendFunc (GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  glClearColor (0, 0, 0, 0);
  glClear (GL_COLOR_BUFFER_BIT);

  self->projection[0] = 2.f / width;
  self->projection[1] = -2.f / height;
  self->projection[2] = -1.f;
  self->projection[3] = 1.f;

  st.sx = st.sy = scale;
  st.opacity = 1.f;
  st.clip.box = (Box) { x0, y0, x1, y1 };
  draw_node (self, &st, root);
  flush (self);

  glDisable (GL_SCISSOR_TEST);
  gdk_draw_context_end_frame_full (context, NULL);
}

static GdkTexture *
gsk_es2_renderer_render_texture (GskRenderer *renderer, GskRenderNode *root, const graphene_rect_t *viewport)
{
  GskEs2Renderer *self = (GskEs2Renderer *) renderer;
  int width = ceilf (viewport->size.width), height = ceilf (viewport->size.height);
  GdkTexture *texture;
  GBytes *bytes;
  guchar *data;
  guint id, framebuffer;
  State st = { 0, };

  gdk_gl_context_make_current (self->context);

  if (width <= 0 || height <= 0 || width > self->driver->max_texture_size || height > self->driver->max_texture_size)
    {
      cairo_surface_t *surface = paint_node (root, 1, 1, viewport->origin.x, viewport->origin.y, MAX (width, 1), MAX (height, 1));

      texture = gdk_texture_new_for_surface (surface);
      cairo_surface_destroy (surface);
      return texture;
    }

  glGenTextures (1, &id);
  glActiveTexture (GL_TEXTURE0);
  glBindTexture (GL_TEXTURE_2D, id);
  glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D (GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
  glGenFramebuffers (1, &framebuffer);
  glBindFramebuffer (GL_FRAMEBUFFER, framebuffer);
  glFramebufferTexture2D (GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, id, 0);

  glViewport (0, 0, width, height);
  glDisable (GL_SCISSOR_TEST);
  glBlendFunc (GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  glClearColor (0, 0, 0, 0);
  glClear (GL_COLOR_BUFFER_BIT);

  /* Not upside down, so that the first row comes first when reading it back */
  self->projection[0] = 2.f / width;
  self->projection[1] = 2.f / height;
  self->projection[2] = -1.f;
  self->projection[3] = -1.f;

  st.sx = st.sy = 1.f;
  st.dx = -viewport->origin.x;
  st.dy = -viewport->origin.y;
  st.opacity = 1.f;
  st.clip.box = (Box) { 0, 0, width, height };
  draw_node (self, &st, root);
  flush (self);

  data = g_malloc_n (height, width * 4);
  glPixelStorei (GL_PACK_ALIGNMENT, 4);
  glReadPixels (0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, data);
  glBindFramebuffer (GL_FRAMEBUFFER, 0);
  glDeleteFramebuffers (1, &framebuffer);
  glDeleteTextures (1, &id);

  bytes = g_bytes_new_take (data, (gsize) width * 4 * height);
  texture = gdk_memory_texture_new (width, height, GDK_MEMORY_R8G8B8A8_PREMULTIPLIED, bytes, width * 4);
  g_bytes_unref (bytes);

  return texture;
}

static void
gsk_es2_renderer_finalize (GObject *object)
{
  GskEs2Renderer *self = (GskEs2Renderer *) object;

  g_array_unref (self->batches);
  g_free (self->vertices);

  G_OBJECT_CLASS (gsk_es2_renderer_parent_class)->finalize (object);
}

static void
gsk_es2_renderer_class_init (GskEs2RendererClass *klass)
{
  GskRendererClass *renderer_class = GSK_RENDERER_CLASS (klass);

  G_OBJECT_CLASS (klass)->finalize = gsk_es2_renderer_finalize;
  renderer_class->realize = gsk_es2_renderer_realize;
  renderer_class->unrealize = gsk_es2_renderer_unrealize;
  renderer_class->render = gsk_es2_renderer_render;
  renderer_class->render_texture = gsk_es2_renderer_render_texture;
}

static void
gsk_es2_renderer_init (GskEs2Renderer *self)
{
  self->batches = g_array_new (FALSE, FALSE, sizeof (Batch));
}

/* }}} */
