// Prints the colour of one pixel of the first output, as "R G B" (0-255), by
// wlr-screencopy into a shared memory buffer. Test helper only.
//
//   shot <x> <y>
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wlr-screencopy-unstable-v1-client.h"

static struct wl_shm *shm;
static struct wl_output *output;
static struct zwlr_screencopy_manager_v1 *manager;
static uint32_t format, width, height, stride, flags;
static int offered, ready, failed;

static void global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
  (void)data;
  (void)version;
  if (strcmp(interface, wl_shm_interface.name) == 0)
    shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
  else if (strcmp(interface, wl_output_interface.name) == 0 && !output)
    output = wl_registry_bind(registry, name, &wl_output_interface, 1);
  else if (strcmp(interface, zwlr_screencopy_manager_v1_interface.name) == 0)
    manager = wl_registry_bind(registry, name, &zwlr_screencopy_manager_v1_interface, 1);
}

static void global_remove(void *data, struct wl_registry *registry, uint32_t name) {
  (void)data;
  (void)registry;
  (void)name;
}

static const struct wl_registry_listener registry_listener = {global, global_remove};

static void frame_buffer(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t f, uint32_t w, uint32_t h, uint32_t s) {
  (void)data;
  (void)frame;
  format = f;
  width = w;
  height = h;
  stride = s;
  offered = 1;
}

static void frame_flags(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t f) {
  (void)data;
  (void)frame;
  flags = f;
}

static void frame_ready(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t hi, uint32_t lo, uint32_t ns) {
  (void)data;
  (void)frame;
  (void)hi;
  (void)lo;
  (void)ns;
  ready = 1;
}

static void frame_failed(void *data, struct zwlr_screencopy_frame_v1 *frame) {
  (void)data;
  (void)frame;
  failed = 1;
}

static const struct zwlr_screencopy_frame_v1_listener frame_listener = {
    .buffer = frame_buffer, .flags = frame_flags, .ready = frame_ready, .failed = frame_failed};

int main(int argc, char **argv) {
  if (argc < 3)
    return 2;
  const uint32_t px = (uint32_t)atoi(argv[1]), py = (uint32_t)atoi(argv[2]);
  struct wl_display *display = wl_display_connect(NULL);
  if (!display)
    return 1;
  struct wl_registry *registry = wl_display_get_registry(display);
  wl_registry_add_listener(registry, &registry_listener, NULL);
  wl_display_roundtrip(display);
  if (!shm || !output || !manager)
    return 1;
  struct zwlr_screencopy_frame_v1 *frame = zwlr_screencopy_manager_v1_capture_output(manager, 0, output);
  zwlr_screencopy_frame_v1_add_listener(frame, &frame_listener, NULL);
  while (!offered && !failed && wl_display_dispatch(display) != -1)
    ;
  if (failed || px >= width || py >= height)
    return 1;
  const size_t size = (size_t)stride * height;
  int fd = memfd_create("shot", MFD_CLOEXEC);
  if (fd < 0 || ftruncate(fd, (off_t)size) < 0)
    return 1;
  uint8_t *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
  struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, (int32_t)width, (int32_t)height, (int32_t)stride, format);
  zwlr_screencopy_frame_v1_copy(frame, buffer);
  while (!ready && !failed && wl_display_dispatch(display) != -1)
    ;
  if (failed)
    return 1;
  const uint32_t row = flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT ? height - 1 - py : py;
  uint32_t pixel;
  memcpy(&pixel, map + (size_t)row * stride + (size_t)px * 4, 4);
  unsigned r, g, b;
  switch (format) {
  case WL_SHM_FORMAT_XRGB8888:
  case WL_SHM_FORMAT_ARGB8888:
    r = (pixel >> 16) & 0xff, g = (pixel >> 8) & 0xff, b = pixel & 0xff;
    break;
  case WL_SHM_FORMAT_XBGR8888:
  case WL_SHM_FORMAT_ABGR8888:
    r = pixel & 0xff, g = (pixel >> 8) & 0xff, b = (pixel >> 16) & 0xff;
    break;
  case WL_SHM_FORMAT_XRGB2101010:
  case WL_SHM_FORMAT_ARGB2101010:
    r = ((pixel >> 20) & 0x3ff) >> 2, g = ((pixel >> 10) & 0x3ff) >> 2, b = (pixel & 0x3ff) >> 2;
    break;
  case WL_SHM_FORMAT_XBGR2101010:
  case WL_SHM_FORMAT_ABGR2101010:
    r = (pixel & 0x3ff) >> 2, g = ((pixel >> 10) & 0x3ff) >> 2, b = ((pixel >> 20) & 0x3ff) >> 2;
    break;
  default:
    fprintf(stderr, "shot: format 0x%x\n", format);
    return 1;
  }
  printf("%u %u %u\n", r, g, b);
  return 0;
}
