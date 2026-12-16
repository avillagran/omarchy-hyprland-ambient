// A stand-in for an Ambient background: a black layer surface over the whole
// output, on the layer and with the namespace Ambient gives its own, until
// stdin closes, or for good with BACKGROUND_FOREVER set. Test helper only.
// With BACKGROUND_BAR="<height> <top margin>" it is a translucent bar
// instead: full width, that tall, that far from the top.
//
//   background <namespace> [bottom|background|top|overlay]
#define _GNU_SOURCE
#include <poll.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wlr-layer-shell-unstable-v1-client.h"

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct wl_surface *surface;
static int bar;

static void global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
  (void)data;
  (void)version;
  if (strcmp(interface, wl_compositor_interface.name) == 0)
    compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
  else if (strcmp(interface, wl_shm_interface.name) == 0)
    shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
  else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0)
    layer_shell = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, 1);
}

static void global_remove(void *data, struct wl_registry *registry, uint32_t name) {
  (void)data;
  (void)registry;
  (void)name;
}

static const struct wl_registry_listener registry_listener = {global, global_remove};

static void configure(void *data, struct zwlr_layer_surface_v1 *layer, uint32_t serial, uint32_t width, uint32_t height) {
  (void)data;
  zwlr_layer_surface_v1_ack_configure(layer, serial);
  int stride = (int)width * 4, size = stride * (int)height;
  int fd = memfd_create("background", MFD_CLOEXEC);
  if (fd < 0 || ftruncate(fd, size) < 0)
    return;
  struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
  struct wl_buffer *buffer =
      wl_shm_pool_create_buffer(pool, 0, (int)width, (int)height, stride, bar ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888);
  if (bar) {
    uint32_t *pixels = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels != MAP_FAILED) {
      for (int i = 0; i < size / 4; i++)
        pixels[i] = 0x80202020; // premultiplied, half transparent
      munmap(pixels, (size_t)size);
    }
  }
  wl_shm_pool_destroy(pool);
  close(fd);
  wl_surface_attach(surface, buffer, 0, 0);
  wl_surface_damage(surface, 0, 0, (int)width, (int)height);
  wl_surface_commit(surface);
}

static int closed;

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *layer) {
  (void)data;
  (void)layer;
  closed = 1;
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {configure, layer_closed};

int main(int argc, char **argv) {
  if (argc < 2)
    return 2;
  uint32_t level = ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM;
  if (argc > 2 && strcmp(argv[2], "background") == 0)
    level = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
  else if (argc > 2 && strcmp(argv[2], "top") == 0)
    level = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
  else if (argc > 2 && strcmp(argv[2], "overlay") == 0)
    level = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;

  struct wl_display *display = wl_display_connect(NULL);
  if (!display)
    return 1;
  struct wl_registry *registry = wl_display_get_registry(display);
  wl_registry_add_listener(registry, &registry_listener, NULL);
  wl_display_roundtrip(display);
  if (!compositor || !shm || !layer_shell)
    return 1;

  surface = wl_compositor_create_surface(compositor);
  struct zwlr_layer_surface_v1 *layer = zwlr_layer_shell_v1_get_layer_surface(layer_shell, surface, NULL, level, argv[1]);
  zwlr_layer_surface_v1_add_listener(layer, &layer_listener, NULL);
  int bar_height = 0, bar_margin = 0;
  if (getenv("BACKGROUND_BAR") && sscanf(getenv("BACKGROUND_BAR"), "%d %d", &bar_height, &bar_margin) >= 1 && bar_height > 0) {
    bar = 1;
    zwlr_layer_surface_v1_set_anchor(layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_size(layer, 0, (uint32_t)bar_height);
    zwlr_layer_surface_v1_set_margin(layer, bar_margin, 0, 0, 0);
  } else {
    zwlr_layer_surface_v1_set_anchor(layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                                ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
  }
  zwlr_layer_surface_v1_set_exclusive_zone(layer, -1);
  wl_surface_commit(surface);

  struct pollfd fds[2] = {{wl_display_get_fd(display), POLLIN, 0}, {0, POLLIN, 0}};
  const nfds_t watched = getenv("BACKGROUND_FOREVER") ? 1 : 2;
  while (!closed) {
    wl_display_flush(display);
    if (poll(fds, watched, -1) < 0)
      continue;
    if (fds[1].revents)
      break;
    if (fds[0].revents && wl_display_dispatch(display) == -1)
      break;
  }
  zwlr_layer_surface_v1_destroy(layer);
  wl_surface_destroy(surface);
  wl_display_roundtrip(display);
  wl_display_disconnect(display);
  return 0;
}
