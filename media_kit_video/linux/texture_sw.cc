// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#include "include/media_kit_video/texture_sw.h"

#include <utility>

struct _TextureSW {
  FlPixelBufferTexture parent_instance;
  GMutex mutex;
  guint8* writing;
  guint8* pending;
  guint8* displayed;
  gboolean has_pending;
  guint32 width;
  guint32 height;
};

G_DEFINE_TYPE(TextureSW, texture_sw, fl_pixel_buffer_texture_get_type())

static void texture_sw_init(TextureSW* self) {
  g_mutex_init(&self->mutex);
  self->writing = g_new0(guint8, SW_RENDERING_PIXEL_BUFFER_SIZE);
  self->pending = g_new0(guint8, SW_RENDERING_PIXEL_BUFFER_SIZE);
  self->displayed = g_new0(guint8, SW_RENDERING_PIXEL_BUFFER_SIZE);
  // Return a valid placeholder until the first frame is published.
  self->width = 1;
  self->height = 1;
}

static void texture_sw_finalize(GObject* object) {
  TextureSW* self = TEXTURE_SW(object);
  g_free(self->writing);
  g_free(self->pending);
  g_free(self->displayed);
  g_mutex_clear(&self->mutex);
  G_OBJECT_CLASS(texture_sw_parent_class)->finalize(object);
}

static void texture_sw_class_init(TextureSWClass* klass) {
  FL_PIXEL_BUFFER_TEXTURE_CLASS(klass)->copy_pixels = texture_sw_copy_pixels;
  G_OBJECT_CLASS(klass)->finalize = texture_sw_finalize;
}

TextureSW* texture_sw_new() {
  return TEXTURE_SW(g_object_new(texture_sw_get_type(), NULL));
}

guint8* texture_sw_get_write_buffer(TextureSW* self) {
  return self->writing;
}

gboolean texture_sw_publish_frame(TextureSW* self, guint32 width, guint32 height) {
  g_mutex_lock(&self->mutex);
  // If Flutter skipped a frame, recycle only the unconsumed pending buffer.
  std::swap(self->writing, self->pending);
  self->has_pending = TRUE;
  gboolean resized = self->width != width || self->height != height;
  self->width = width;
  self->height = height;
  g_mutex_unlock(&self->mutex);
  return resized;
}

gboolean texture_sw_copy_pixels(FlPixelBufferTexture* texture,
                                const guint8** buffer,
                                guint32* width,
                                guint32* height,
                                GError** error) {
  TextureSW* self = TEXTURE_SW(texture);
  g_mutex_lock(&self->mutex);
  // Flutter uploads the pixels after this callback returns. Only its next
  // request can release the previously displayed buffer back to the producer.
  if (self->has_pending) {
    std::swap(self->displayed, self->pending);
    self->has_pending = FALSE;
  }
  *buffer = self->displayed;
  *width = self->width;
  *height = self->height;
  g_mutex_unlock(&self->mutex);
  return TRUE;
}
