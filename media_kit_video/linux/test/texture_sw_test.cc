/*
 * Run from media_kit_video/linux with FLUTTER_EPHEMERAL pointing at a
 * built Flutter app's linux/flutter/ephemeral directory.
 *
 * c++ -I"$FLUTTER_EPHEMERAL" test/texture_sw_test.cc texture_sw.cc \
 *     -L"$FLUTTER_EPHEMERAL" -Wl,-rpath,"$FLUTTER_EPHEMERAL" \
 *     -lflutter_linux_gtk $(pkg-config --cflags --libs gtk+-3.0) -o sw_test
 * ./sw_test
 */

#include "../include/media_kit_video/texture_sw.h"

static const guint8* acquire(TextureSW* texture, guint32 expected_width,
                             guint32 expected_height) {
  const guint8* pixels = nullptr;
  guint32 width = 0, height = 0;
  g_assert_true(texture_sw_copy_pixels(FL_PIXEL_BUFFER_TEXTURE(texture), &pixels,
                                       &width, &height, nullptr));
  g_assert_nonnull(pixels);
  g_assert_cmpuint(width, ==, expected_width);
  g_assert_cmpuint(height, ==, expected_height);
  return pixels;
}

int main() {
  g_autoptr(TextureSW) texture = texture_sw_new();
  acquire(texture, 1, 1);

  texture_sw_get_write_buffer(texture)[0] = 1;
  g_assert_true(texture_sw_publish_frame(texture, 640, 360));
  const guint8* held = acquire(texture, 640, 360);
  g_assert_cmpuint(held[0], ==, 1);

  // The raster thread may still be uploading frame 1 when several more
  // frames arrive, including a resize. A rotating index alone would wrap.
  for (guint8 frame = 2; frame <= 8; ++frame) {
    guint8* writing = texture_sw_get_write_buffer(texture);
    g_assert_true(writing != held);
    writing[0] = frame;
    gboolean resized = texture_sw_publish_frame(texture, 1280, 720);
    g_assert_cmpint(resized, ==, frame == 2);
    g_assert_cmpuint(held[0], ==, 1);
  }

  // Take only the latest complete frame. A redraw during an unfinished
  // render must return the same pixels and dimensions.
  held = acquire(texture, 1280, 720);
  g_assert_cmpuint(held[0], ==, 8);
  texture_sw_get_write_buffer(texture)[0] = 9;
  g_assert_true(acquire(texture, 1280, 720) == held);
  g_assert_cmpuint(held[0], ==, 8);
  g_assert_false(texture_sw_publish_frame(texture, 1280, 720));
  g_assert_cmpuint(acquire(texture, 1280, 720)[0], ==, 9);
  return 0;
}
