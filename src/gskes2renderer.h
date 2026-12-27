/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* A renderer for old GPUs that only have OpenGL ES 2, see gskes2renderer.c */
#pragma once

#include <gsk/gskrenderer.h>

G_BEGIN_DECLS

#define GSK_TYPE_ES2_RENDERER (gsk_es2_renderer_get_type ())

GType gsk_es2_renderer_get_type (void) G_GNUC_CONST;

G_END_DECLS
