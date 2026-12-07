// Exercise the patched tracker against an X server (Xvfb or a desktop).
// Linker wrappers make startup, a continuously busy event queue and the
// worker's wait for X events repeatable.
#include <assert.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xcb/xcb.h>
#include "overlay_window.h"

static uv_thread_t main_thread;
static atomic_int disconnects;
static atomic_bool flood_events;
static atomic_int events_seen;
static atomic_bool hold_worker_wait;
static atomic_bool worker_held;
static atomic_bool hold_worker_bounds;
static atomic_bool worker_bounds_held;
static atomic_int attaches;
static atomic_int detaches;
static atomic_int moveresizes;
static _Atomic enum ow_event_type last_attachment;

xcb_connection_t* __real_xcb_connect(const char*, int*);
void __real_xcb_disconnect(xcb_connection_t*);
xcb_generic_event_t* __real_xcb_poll_for_event(xcb_connection_t*);
int __real_poll(struct pollfd*, nfds_t, int);
xcb_get_geometry_reply_t* __real_xcb_get_geometry_reply(xcb_connection_t*, xcb_get_geometry_cookie_t,
                                                        xcb_generic_error_t**);

xcb_connection_t* __wrap_xcb_connect(const char* display, int* screen) {
  // Make stop happen before the worker has opened its connection.
  usleep(10000);
  return __real_xcb_connect(display, screen);
}

void __wrap_xcb_disconnect(xcb_connection_t* connection) {
  uv_thread_t current = uv_thread_self();
  assert(!uv_thread_equal(&current, &main_thread));
  assert(connection != NULL);
  atomic_fetch_add(&disconnects, 1);
  __real_xcb_disconnect(connection);
}

xcb_generic_event_t* __wrap_xcb_poll_for_event(xcb_connection_t* connection) {
  if (atomic_load(&flood_events)) {
    atomic_fetch_add(&events_seen, 1);
    // An ignored event keeps the queue busy without modifying the desktop.
    return calloc(1, sizeof(xcb_generic_event_t));
  }
  return __real_xcb_poll_for_event(connection);
}

int __wrap_poll(struct pollfd* fds, nfds_t count, int timeout) {
  // Hold the worker after it drained XCB but before it sleeps on the socket,
  // the window in which a reply read on another thread could take its events.
  if (timeout < 0 && atomic_load(&hold_worker_wait)) {
    atomic_store(&worker_held, true);
    while (atomic_load(&hold_worker_wait)) usleep(1000);
  }
  return __real_poll(fds, count, timeout);
}

xcb_get_geometry_reply_t* __wrap_xcb_get_geometry_reply(xcb_connection_t* connection,
                                                        xcb_get_geometry_cookie_t cookie,
                                                        xcb_generic_error_t** error) {
  // Hold the worker while it reads the bounds of a window it is attaching to.
  if (atomic_load(&hold_worker_bounds)) {
    atomic_store(&worker_bounds_held, true);
    while (atomic_load(&hold_worker_bounds)) usleep(1000);
  }
  return __real_xcb_get_geometry_reply(connection, cookie, error);
}

void ow_emit_event(struct ow_event* event) {
  if (event->type == OW_ATTACH || event->type == OW_DETACH) atomic_store(&last_attachment, event->type);
  if (event->type == OW_ATTACH) atomic_fetch_add(&attaches, 1);
  if (event->type == OW_DETACH) atomic_fetch_add(&detaches, 1);
  if (event->type == OW_MOVERESIZE) atomic_fetch_add(&moveresizes, 1);
}

static bool wait_for(atomic_int* counter, int value) {
  for (int i = 0; i < 1000 && atomic_load(counter) < value; ++i) usleep(1000);
  return atomic_load(counter) >= value;
}

static void sync_x(xcb_connection_t* connection) {
  free(xcb_get_input_focus_reply(connection, xcb_get_input_focus(connection), NULL));
}

static xcb_atom_t intern(xcb_connection_t* connection, const char* name) {
  xcb_intern_atom_reply_t* reply = xcb_intern_atom_reply(
    connection, xcb_intern_atom(connection, 0, strlen(name), name), NULL);
  assert(reply != NULL);
  xcb_atom_t atom = reply->atom;
  free(reply);
  return atom;
}

static char** titles_of(const char* title) {
  char** titles = malloc(sizeof(char*));
  titles[0] = strdup(title);
  return titles;
}

// Maps a window with the title and makes it the active one.
static xcb_window_t activate_window(xcb_connection_t* desktop, const char* title) {
  xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(desktop)).data;
  xcb_window_t window = xcb_generate_id(desktop);
  xcb_create_window(desktop, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, 640, 480, 0,
                    XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, 0, NULL);
  xcb_change_property(desktop, XCB_PROP_MODE_REPLACE, window, intern(desktop, "_NET_WM_NAME"),
                      intern(desktop, "UTF8_STRING"), 8, strlen(title), title);
  xcb_map_window(desktop, window);
  xcb_change_property(desktop, XCB_PROP_MODE_REPLACE, screen->root, intern(desktop, "_NET_ACTIVE_WINDOW"),
                      XCB_ATOM_WINDOW, 32, 1, &window);
  sync_x(desktop);
  return window;
}

// Retargeting while X events are pending must not leave them queued in XCB
// where the waiting worker cannot see them.
static void check_retarget_keeps_events(xcb_connection_t* desktop) {
  xcb_window_t game = activate_window(desktop, "Game");

  ow_start_hook(titles_of("Game"), 1, NULL);
  assert(wait_for(&attaches, 1));

  // Wake the worker with an event it ignores, so its next wait is held.
  atomic_store(&hold_worker_wait, true);
  xcb_change_property(desktop, XCB_PROP_MODE_REPLACE, game, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8, 4, "game");
  sync_x(desktop);
  while (!atomic_load(&worker_held)) usleep(1000);

  uint32_t size[] = { 800, 600 };
  xcb_configure_window(desktop, game, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, size);
  sync_x(desktop);
  ow_set_target_titles(titles_of("Game"), 1);
  atomic_store(&hold_worker_wait, false);

  bool resized = wait_for(&moveresizes, 1);
  ow_stop_hook();
  assert(resized && "the resize was never handled");
}

// Clearing the target while the worker is attaching to it must leave the
// target detached.
static void check_clear_during_attach(xcb_connection_t* desktop) {
  activate_window(desktop, "Cleared");
  int detaches_before = atomic_load(&detaches);

  atomic_store(&hold_worker_bounds, true);
  ow_start_hook(titles_of("Cleared"), 1, NULL);
  while (!atomic_load(&worker_bounds_held)) usleep(1000);
  ow_clear_target();
  atomic_store(&hold_worker_bounds, false);

  wait_for(&detaches, detaches_before + 1);
  ow_stop_hook();
  assert(atomic_load(&last_attachment) == OW_DETACH && "the cleared window was attached");
}

int main(void) {
  main_thread = uv_thread_self();
  ow_stop_hook(); // Imported but never started.
  if (!getenv("DISPLAY") || !*getenv("DISPLAY")) {
    ow_start_hook(NULL, 0, NULL);
    ow_stop_hook();
    ow_stop_hook();
    assert(atomic_load(&disconnects) == 1);
    puts("Native tracker passed: failed X connection.");
    return 0;
  }
  for (int i = 0; i < 100; ++i) {
    ow_start_hook(NULL, 0, NULL);
    ow_stop_hook();
    ow_stop_hook(); // Explicit stop followed by environment cleanup.
    assert(atomic_load(&disconnects) == i + 1);
  }

  ow_start_hook(NULL, 0, NULL);
  usleep(100000); // Worker waiting for X events on an idle desktop.
  ow_stop_hook();
  assert(atomic_load(&disconnects) == 101);

  atomic_store(&flood_events, true);
  ow_start_hook(NULL, 0, NULL);
  while (atomic_load(&events_seen) < 1000) usleep(1000);
  ow_stop_hook();
  assert(atomic_load(&disconnects) == 102);
  atomic_store(&flood_events, false);

  // Stays open between checks, since Xvfb resets when its last client leaves.
  xcb_connection_t* desktop = __real_xcb_connect(NULL, NULL);
  assert(!xcb_connection_has_error(desktop));
  check_retarget_keeps_events(desktop);
  check_clear_during_attach(desktop);
  __real_xcb_disconnect(desktop);
  puts("Native tracker passed: immediate stop, idle stop, repeated cleanup, busy queue, retarget, clear.");
  return 0;
}
