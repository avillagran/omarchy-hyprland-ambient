// A stand-in for a hardware video background: a layer surface fed NV12
// dmabufs the way a V4L2 decoder may hand them out (one dmabuf a plane,
// LINEAR), created with create_immed (Hyprland advertises no YUV format) and
// committed in turn from two buffers, then held until stdin closes. Every
// pixel is the same Y U V, so a screenshot tells what the compositor made of
// it. Test helper only.
//
//   nv12 <namespace> <background|bottom|top|overlay> <frames> <Y> <U> <V> [width height]
//
// With a size the surface sits at the output's top left corner at that size
// (an SD frame); without, it covers the output. Prints "committed N" once the
// frames are in, "failed" when the compositor refused the buffers.
#define _GNU_SOURCE
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <wayland-client.h>

#include "linux-dmabuf-v1-client.h"
#include "wlr-layer-shell-unstable-v1-client.h"

static struct wl_compositor *compositor;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct zwp_linux_dmabuf_v1 *dmabuf;
static uint32_t width, height;
static int configured, closed, refused;

static void global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
  (void)data;
  if (strcmp(interface, wl_compositor_interface.name) == 0)
    compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
  else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0)
    layer_shell = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, 1);
  else if (strcmp(interface, zwp_linux_dmabuf_v1_interface.name) == 0 && version >= 2)
    dmabuf = wl_registry_bind(registry, name, &zwp_linux_dmabuf_v1_interface, 3);
}

static void global_remove(void *data, struct wl_registry *registry, uint32_t name) {
  (void)data;
  (void)registry;
  (void)name;
}

static const struct wl_registry_listener registry_listener = {global, global_remove};

static void configure(void *data, struct zwlr_layer_surface_v1 *layer, uint32_t serial, uint32_t w, uint32_t h) {
  (void)data;
  zwlr_layer_surface_v1_ack_configure(layer, serial);
  width = w;
  height = h;
  configured = 1;
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *layer) {
  (void)data;
  (void)layer;
  closed = 1;
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {configure, layer_closed};

static void params_created(void *data, struct zwp_linux_buffer_params_v1 *params, struct wl_buffer *buffer) {
  (void)data;
  (void)params;
  (void)buffer;
}

static void params_failed(void *data, struct zwp_linux_buffer_params_v1 *params) {
  (void)data;
  (void)params;
  refused = 1;
}

static const struct zwp_linux_buffer_params_v1_listener params_listener = {params_created, params_failed};

// Fills a w x h plane of `bpp` bytes a pixel with `pattern` (bpp bytes). It
// writes through gbm_bo_map, which every driver backs (on NVIDIA the dmabuf
// itself cannot be written through a CPU mapping), and through an mmap of the
// dmabuf where gbm_bo_map is missing.
static int fill(struct gbm_bo *bo, uint32_t w, uint32_t h, const uint8_t *pattern, uint32_t bpp) {
  uint32_t stride = 0;
  void *map_data = NULL;
  uint8_t *map = gbm_bo_map(bo, 0, 0, w, h, GBM_BO_TRANSFER_WRITE, &stride, &map_data);
  if (map) {
    for (uint32_t row = 0; row < h; row++)
      for (uint32_t x = 0; x < w; x++)
        memcpy(map + row * stride + x * bpp, pattern, bpp);
    gbm_bo_unmap(bo, map_data);
    return 0;
  }
  int fd = gbm_bo_get_fd(bo);
  off_t size = lseek(fd, 0, SEEK_END);
  map = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (map == MAP_FAILED) {
    close(fd);
    return -1;
  }
  stride = gbm_bo_get_stride(bo);
  // CPU access to a dmabuf is bracketed, or the writes may never reach what
  // the GPU reads.
  struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE};
  ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
  for (uint32_t row = 0; row < h; row++)
    for (uint32_t x = 0; x < w; x++)
      memcpy(map + row * stride + x * bpp, pattern, bpp);
  sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
  ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
  munmap(map, (size_t)size);
  close(fd);
  return 0;
}

// One NV12 frame, every pixel Y U V, as a wl_buffer: the luma plane in an R8
// buffer and the interleaved chroma plane in a GR88 one, two dmabufs the way
// a V4L2 decoder may hand them out.
static struct wl_buffer *nv12_buffer(struct gbm_device *gbm, uint8_t y, uint8_t u, uint8_t v) {
  struct gbm_bo *luma = gbm_bo_create(gbm, width, height, GBM_FORMAT_R8, GBM_BO_USE_LINEAR);
  struct gbm_bo *chroma = gbm_bo_create(gbm, (width + 1) / 2, (height + 1) / 2, GBM_FORMAT_GR88, GBM_BO_USE_LINEAR);
  if (!luma || !chroma) {
    fprintf(stderr, "nv12: no R8/GR88 LINEAR buffers from GBM\n");
    return NULL;
  }
  const uint8_t uv[2] = {u, v};
  if (fill(luma, width, height, &y, 1) < 0 || fill(chroma, (width + 1) / 2, (height + 1) / 2, uv, 2) < 0) {
    fprintf(stderr, "nv12: cannot write the buffers\n");
    return NULL;
  }
  const uint64_t modifier = gbm_bo_get_modifier(luma);
  if (gbm_bo_get_modifier(chroma) != modifier) {
    fprintf(stderr, "nv12: the planes have different modifiers\n");
    return NULL;
  }
  const int fd0 = gbm_bo_get_fd(luma), fd1 = gbm_bo_get_fd(chroma);
  struct zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params(dmabuf);
  zwp_linux_buffer_params_v1_add_listener(params, &params_listener, NULL);
  zwp_linux_buffer_params_v1_add(params, fd0, 0, gbm_bo_get_offset(luma, 0), gbm_bo_get_stride(luma), (uint32_t)(modifier >> 32), (uint32_t)modifier);
  zwp_linux_buffer_params_v1_add(params, fd1, 1, gbm_bo_get_offset(chroma, 0), gbm_bo_get_stride(chroma), (uint32_t)(modifier >> 32), (uint32_t)modifier);
  struct wl_buffer *buffer = zwp_linux_buffer_params_v1_create_immed(params, (int32_t)width, (int32_t)height, DRM_FORMAT_NV12, 0);
  close(fd0);
  close(fd1);
  return buffer;
}

int main(int argc, char **argv) {
  if (argc < 7)
    return 2;
  uint32_t level = ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM;
  if (strcmp(argv[2], "background") == 0)
    level = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
  else if (strcmp(argv[2], "top") == 0)
    level = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
  else if (strcmp(argv[2], "overlay") == 0)
    level = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
  const int frames = atoi(argv[3]);
  const uint8_t y = (uint8_t)atoi(argv[4]), u = (uint8_t)atoi(argv[5]), v = (uint8_t)atoi(argv[6]);
  const uint32_t want_w = argc > 8 ? (uint32_t)atoi(argv[7]) : 0, want_h = argc > 8 ? (uint32_t)atoi(argv[8]) : 0;

  struct wl_display *display = wl_display_connect(NULL);
  if (!display)
    return 1;
  struct wl_registry *registry = wl_display_get_registry(display);
  wl_registry_add_listener(registry, &registry_listener, NULL);
  wl_display_roundtrip(display);
  if (!compositor || !layer_shell || !dmabuf) {
    fprintf(stderr, "nv12: missing a global\n");
    return 1;
  }
  const char *node = getenv("RENDER_NODE") ? getenv("RENDER_NODE") : "/dev/dri/renderD128";
  int drm = open(node, O_RDWR | O_CLOEXEC);
  struct gbm_device *gbm = drm >= 0 ? gbm_create_device(drm) : NULL;
  if (!gbm) {
    fprintf(stderr, "nv12: no GBM device on %s\n", node);
    return 1;
  }

  struct wl_surface *surface = wl_compositor_create_surface(compositor);
  struct zwlr_layer_surface_v1 *layer = zwlr_layer_shell_v1_get_layer_surface(layer_shell, surface, NULL, level, argv[1]);
  zwlr_layer_surface_v1_add_listener(layer, &layer_listener, NULL);
  if (want_w && want_h) {
    zwlr_layer_surface_v1_set_anchor(layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
    zwlr_layer_surface_v1_set_size(layer, want_w, want_h);
  } else {
    zwlr_layer_surface_v1_set_anchor(layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                                                ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
  }
  zwlr_layer_surface_v1_set_exclusive_zone(layer, -1);
  wl_surface_commit(surface);
  while (!configured && wl_display_dispatch(display) != -1)
    ;
  if (!width || !height)
    return 1;

  struct wl_buffer *buffers[2] = {nv12_buffer(gbm, y, u, v), nv12_buffer(gbm, y, u, v)};
  wl_display_roundtrip(display);
  if (!buffers[0] || !buffers[1] || refused) {
    printf("failed\n");
    fflush(stdout);
    return 1;
  }
  for (int frame = 0; frame < frames && !closed; frame++) {
    wl_surface_attach(surface, buffers[frame % 2], 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, (int32_t)width, (int32_t)height);
    wl_surface_commit(surface);
    wl_display_roundtrip(display);
    usleep(20000);
  }
  printf("committed %d\n", frames);
  fflush(stdout);

  struct pollfd fds[2] = {{wl_display_get_fd(display), POLLIN, 0}, {0, POLLIN, 0}};
  while (!closed) {
    wl_display_flush(display);
    if (poll(fds, 2, -1) < 0)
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
