// Locks the session with ext-session-lock-v1 until its stdin closes, then
// unlocks it. Shows a black lock surface on every output, as a real lock
// screen would, and prints "locked" once the compositor confirms. Test helper
// only.
#define _GNU_SOURCE
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "ext-session-lock-v1-client.h"

#define MAX_OUTPUTS 8

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct ext_session_lock_manager_v1 *manager;
static struct wl_output *outputs[MAX_OUTPUTS];
static struct wl_surface *surfaces[MAX_OUTPUTS];
static int output_count;
static int done;
static int locked;

static void global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
  (void)data;
  (void)version;
  if (strcmp(interface, wl_compositor_interface.name) == 0)
    compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
  else if (strcmp(interface, wl_shm_interface.name) == 0)
    shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
  else if (strcmp(interface, wl_output_interface.name) == 0 && output_count < MAX_OUTPUTS)
    outputs[output_count++] = wl_registry_bind(registry, name, &wl_output_interface, 1);
  else if (strcmp(interface, ext_session_lock_manager_v1_interface.name) == 0)
    manager = wl_registry_bind(registry, name, &ext_session_lock_manager_v1_interface, 1);
}

static void global_remove(void *data, struct wl_registry *registry, uint32_t name) {
  (void)data;
  (void)registry;
  (void)name;
}

static const struct wl_registry_listener registry_listener = {global, global_remove};

static void configure(void *data, struct ext_session_lock_surface_v1 *lock_surface, uint32_t serial, uint32_t width, uint32_t height) {
  struct wl_surface *surface = data;
  ext_session_lock_surface_v1_ack_configure(lock_surface, serial);
  int stride = (int)width * 4, size = stride * (int)height;
  int fd = memfd_create("lock", MFD_CLOEXEC);
  if (fd < 0 || ftruncate(fd, size) < 0)
    return;
  void *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (pixels != MAP_FAILED) {
    memset(pixels, 0, size);
    munmap(pixels, size);
  }
  struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
  struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, (int)width, (int)height, stride, WL_SHM_FORMAT_XRGB8888);
  wl_shm_pool_destroy(pool);
  close(fd);
  wl_surface_attach(surface, buffer, 0, 0);
  wl_surface_damage(surface, 0, 0, (int)width, (int)height);
  wl_surface_commit(surface);
}

static const struct ext_session_lock_surface_v1_listener surface_listener = {configure};

static void on_locked(void *data, struct ext_session_lock_v1 *lock) {
  (void)data;
  (void)lock;
  locked = 1;
  puts("locked");
  fflush(stdout);
}

static void on_finished(void *data, struct ext_session_lock_v1 *lock) {
  (void)data;
  (void)lock;
  fputs("lock refused\n", stderr);
  done = 1;
}

static const struct ext_session_lock_v1_listener lock_listener = {on_locked, on_finished};

int main(void) {
  struct wl_display *display = wl_display_connect(NULL);
  if (!display)
    return 1;
  struct wl_registry *registry = wl_display_get_registry(display);
  wl_registry_add_listener(registry, &registry_listener, NULL);
  wl_display_roundtrip(display);
  if (!manager || !compositor || !shm)
    return 1;

  struct ext_session_lock_v1 *lock = ext_session_lock_manager_v1_lock(manager);
  ext_session_lock_v1_add_listener(lock, &lock_listener, NULL);
  for (int i = 0; i < output_count; i++) {
    surfaces[i] = wl_compositor_create_surface(compositor);
    struct ext_session_lock_surface_v1 *lock_surface = ext_session_lock_v1_get_lock_surface(lock, surfaces[i], outputs[i]);
    ext_session_lock_surface_v1_add_listener(lock_surface, &surface_listener, surfaces[i]);
  }

  // libwayland retries a poll a signal interrupts, so the cue to unlock is
  // stdin closing rather than a signal.
  struct pollfd fds[2] = {{wl_display_get_fd(display), POLLIN, 0}, {0, POLLIN, 0}};
  while (!done) {
    wl_display_flush(display);
    if (poll(fds, 2, -1) < 0)
      continue;
    if (fds[1].revents)
      break;
    if (fds[0].revents && wl_display_dispatch(display) == -1)
      break;
  }
  if (locked) {
    ext_session_lock_v1_unlock_and_destroy(lock);
    wl_display_roundtrip(display);
  }
  wl_display_disconnect(display);
  return 0;
}
