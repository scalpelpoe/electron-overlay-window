#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <xcb/xcb.h>
#include "overlay_window.h"

static xcb_connection_t* x_conn;
static xcb_window_t root;
static xcb_atom_t ATOM_NET_ACTIVE_WINDOW;
static xcb_atom_t ATOM_NET_WM_NAME;
static xcb_atom_t ATOM_UTF8_STRING;
static xcb_atom_t ATOM_NET_WM_STATE;
static xcb_atom_t ATOM_NET_WM_STATE_FULLSCREEN;

struct ow_target_window
{
  char** titles;
  size_t titles_count;
  xcb_window_t window_id;
  bool is_focused;
  bool is_destroyed;
  bool is_fullscreen;
};

struct ow_overlay_window
{
  xcb_window_t window_id;
};

static xcb_window_t active_window = XCB_WINDOW_NONE;
// Guards queued_titles.
static uv_mutex_t target_mutex;
// Closing the write end wakes the worker without freeing its XCB connection.
// Created before the worker starts, so an immediate stop cannot be lost.
static int stop_pipe[2] = {-1, -1};
// Signaled when titles are queued, so the worker applies them and checks the
// active window on its own. Reading a reply on the worker's connection from
// another thread would move pending events into XCB's queue, where the worker,
// waiting on the socket, would not see them until unrelated traffic arrived.
static int retarget_fd = -1;
// Cleanup also runs when the addon was imported without starting its tracker.
static bool hook_started = false;

static struct ow_target_window target_info = {
  .titles = NULL,
  .titles_count = 0,
  .window_id = XCB_WINDOW_NONE,
  .is_focused = false,
  .is_destroyed = false,
  .is_fullscreen = false
};

// Title changes from the main thread wait here for the worker, so a running
// worker is the only thread that touches target_info. Otherwise an attach in
// progress could finish after the target was cleared.
static struct {
  bool pending;
  char** titles;
  size_t count;
} queued_titles = { .pending = false, .titles = NULL, .count = 0 };

static struct ow_overlay_window overlay_info = {
  .window_id = XCB_WINDOW_NONE
};

static void update_overlay_bounds(const struct ow_window_bounds* bounds) {
  if (overlay_info.window_id == XCB_WINDOW_NONE) {
    return;
  }

  const uint16_t mask =
    XCB_CONFIG_WINDOW_X |
    XCB_CONFIG_WINDOW_Y |
    XCB_CONFIG_WINDOW_WIDTH |
    XCB_CONFIG_WINDOW_HEIGHT;
  const uint32_t values[] = {
    (uint32_t)bounds->x,
    (uint32_t)bounds->y,
    bounds->width,
    bounds->height
  };
  xcb_configure_window(x_conn, overlay_info.window_id, mask, values);
}

static xcb_window_t get_active_window() {
  xcb_get_property_reply_t* prop_reply = xcb_get_property_reply(x_conn, xcb_get_property(x_conn, 0, root, ATOM_NET_ACTIVE_WINDOW, XCB_ATOM_WINDOW, 0, 1), NULL);
  if (prop_reply == NULL) {
    return XCB_WINDOW_NONE;
  }
  if (xcb_get_property_value_length(prop_reply) < (int)sizeof(xcb_window_t)) {
    free(prop_reply);
    return XCB_WINDOW_NONE;
  }
  xcb_window_t active_window = *((xcb_window_t*)xcb_get_property_value(prop_reply));
  free(prop_reply);
  return active_window;
}

static bool get_title(xcb_window_t wid, char** title) {
  if (wid == XCB_WINDOW_NONE) {
    *title = NULL;
    return true;
  }
  xcb_get_property_reply_t* prop_reply = xcb_get_property_reply(x_conn, xcb_get_property(x_conn, 0, wid, ATOM_NET_WM_NAME, ATOM_UTF8_STRING, 0, 100000), NULL);
  if (prop_reply == NULL) {
    return false;
  }
  int buffLenUtf8 = xcb_get_property_value_length(prop_reply);
  if (buffLenUtf8 == 0) {
    *title = NULL;
    free(prop_reply);
    return true;
  }
  *title = malloc(buffLenUtf8 + 1);
  memcpy(*title, xcb_get_property_value(prop_reply), buffLenUtf8);
  (*title)[buffLenUtf8] = '\0';
  free(prop_reply);
  return true;
}

static bool get_content_bounds_conn(xcb_connection_t* conn, xcb_window_t root_win, xcb_window_t wid, struct ow_window_bounds* bounds) {
  xcb_get_geometry_reply_t* geometry = xcb_get_geometry_reply(conn, xcb_get_geometry(conn, wid), NULL);
  if (geometry == NULL) {
    return false;
  }
  xcb_translate_coordinates_reply_t* translated = xcb_translate_coordinates_reply(conn, xcb_translate_coordinates(conn, wid, root_win, 0, 0), NULL);
  if (translated == NULL) {
    free(geometry);
    return false;
  }

  bounds->x = translated->dst_x;
  bounds->y = translated->dst_y;
  bounds->width = geometry->width;
  bounds->height = geometry->height;
  free(translated);
  free(geometry);
  return true;
}

static bool get_content_bounds(xcb_window_t wid, struct ow_window_bounds* bounds) {
  return get_content_bounds_conn(x_conn, root, wid, bounds);
}

/** Whether a title property reply holds a non-empty title. */
static bool has_title(xcb_get_property_reply_t* reply) {
  return reply != NULL && reply->format == 8 && reply->value_len + reply->bytes_after > 0;
}

/** Whether a title property reply is exactly `title`. The property may have
 *  been fetched only up to `length` bytes, so a longer title is told apart by
 *  the bytes left after the fetched part. */
static bool title_equals(xcb_get_property_reply_t* reply, const char* title, size_t length) {
  return reply->bytes_after == 0 &&
         (size_t)xcb_get_property_value_length(reply) == length &&
         memcmp(xcb_get_property_value(reply), title, length) == 0;
}

struct window_lookup {
  xcb_window_t wid;
  xcb_get_window_attributes_cookie_t attributes;
  xcb_get_property_cookie_t net_wm_name;
  xcb_get_property_cookie_t wm_name;
  bool matches;
};

/** Searches the window tree for a viewable window titled `title`, one tree
 *  level at a time. All requests for a level are sent before any of their
 *  replies is read, so a lookup takes a few round trips per level rather than
 *  several per window, and titles are fetched only far enough to compare.
 *  Subtrees that are not viewable are skipped, since no window in them is
 *  viewable either. Within a level, matches are tried from the top of the
 *  stacking order, and one whose geometry cannot be read is passed over. */
static bool find_viewable_window(xcb_connection_t* conn, xcb_window_t root_win,
                                 xcb_atom_t net_wm_name, xcb_atom_t utf8_string,
                                 const char* title, struct ow_window_bounds* out) {
  size_t length = strlen(title);
  uint32_t long_length = (uint32_t)((length + 3) / 4);
  xcb_window_t* parents = malloc(sizeof(xcb_window_t));
  if (parents == NULL) {
    return false;
  }
  parents[0] = root_win;
  size_t parent_count = 1;
  bool found = false;
  bool failed = false;

  while (parent_count > 0 && !found && !failed) {
    xcb_query_tree_cookie_t* trees = malloc(parent_count * sizeof(xcb_query_tree_cookie_t));
    if (trees == NULL) {
      break;
    }
    for (size_t i = 0; i < parent_count; ++i) {
      trees[i] = xcb_query_tree(conn, parents[i]);
    }

    struct window_lookup* windows = NULL;
    size_t window_count = 0;
    for (size_t i = 0; i < parent_count && !failed; ++i) {
      xcb_query_tree_reply_t* tree = xcb_query_tree_reply(conn, trees[i], NULL);
      if (tree == NULL) {
        continue;
      }
      xcb_window_t* children = xcb_query_tree_children(tree);
      int child_count = xcb_query_tree_children_length(tree);
      if (child_count <= 0) {
        free(tree);
        continue;
      }
      struct window_lookup* grown = realloc(windows, (window_count + child_count) * sizeof(struct window_lookup));
      if (grown == NULL) {
        failed = true;
      } else {
        windows = grown;
        for (int j = 0; j < child_count; ++j) {
          xcb_window_t wid = children[j];
          windows[window_count++] = (struct window_lookup){
            .wid = wid,
            .attributes = xcb_get_window_attributes(conn, wid),
            .net_wm_name = xcb_get_property(conn, 0, wid, net_wm_name, utf8_string, 0, long_length),
            .wm_name = xcb_get_property(conn, 0, wid, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 0, long_length),
            .matches = false
          };
        }
      }
      free(tree);
    }
    free(trees);
    free(parents);
    parents = NULL;
    parent_count = 0;

    if (!failed && window_count > 0) {
      parents = malloc(window_count * sizeof(xcb_window_t));
      failed = parents == NULL;
    }
    // Replies left unread when this fails are dropped with the connection.
    for (size_t k = 0; k < window_count && !failed; ++k) {
      xcb_get_window_attributes_reply_t* attributes =
        xcb_get_window_attributes_reply(conn, windows[k].attributes, NULL);
      xcb_get_property_reply_t* net_name = xcb_get_property_reply(conn, windows[k].net_wm_name, NULL);
      xcb_get_property_reply_t* wm_name = xcb_get_property_reply(conn, windows[k].wm_name, NULL);
      if (attributes != NULL && attributes->map_state == XCB_MAP_STATE_VIEWABLE) {
        parents[parent_count++] = windows[k].wid;
        xcb_get_property_reply_t* name = has_title(net_name) ? net_name : wm_name;
        windows[k].matches = has_title(name) && title_equals(name, title, length);
      }
      free(attributes);
      free(net_name);
      free(wm_name);
    }

    for (size_t k = window_count; k-- > 0 && !found && !failed;) {
      if (windows[k].matches) {
        found = get_content_bounds_conn(conn, root_win, windows[k].wid, out);
      }
    }
    free(windows);
  }
  free(parents);
  return found;
}

/** Looks up a viewable window by title using a private X connection. The
 *  tracker thread owns `x_conn`, so querying from the Node thread needs its
 *  own connection. This is needed on Wayland compositors that do not maintain
 *  X11's `_NET_ACTIVE_WINDOW`, where the event hook never sees an ATTACH. */
bool ow_find_window_bounds(const char* title, struct ow_window_bounds* out) {
  if (title == NULL || out == NULL || title[0] == '\0') {
    return false;
  }
  xcb_connection_t* conn = xcb_connect(NULL, NULL);
  if (conn == NULL || xcb_connection_has_error(conn)) {
    if (conn != NULL) xcb_disconnect(conn);
    return false;
  }
  xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;
  if (screen == NULL) {
    xcb_disconnect(conn);
    return false;
  }
  xcb_intern_atom_cookie_t name_cookie = xcb_intern_atom(conn, 0, strlen("_NET_WM_NAME"), "_NET_WM_NAME");
  xcb_intern_atom_cookie_t utf8_cookie = xcb_intern_atom(conn, 0, strlen("UTF8_STRING"), "UTF8_STRING");
  xcb_intern_atom_reply_t* name = xcb_intern_atom_reply(conn, name_cookie, NULL);
  xcb_intern_atom_reply_t* utf8 = xcb_intern_atom_reply(conn, utf8_cookie, NULL);
  if (name == NULL || utf8 == NULL) {
    free(name);
    free(utf8);
    xcb_disconnect(conn);
    return false;
  }
  bool found = find_viewable_window(conn, screen->root, name->atom, utf8->atom, title, out);
  free(name);
  free(utf8);
  xcb_disconnect(conn);
  return found;
}

static bool is_fullscreen_window(xcb_window_t wid, bool* is_fullscreen) {
  xcb_get_property_reply_t* prop_reply = xcb_get_property_reply(x_conn, xcb_get_property(x_conn, 0, wid, ATOM_NET_WM_STATE, XCB_ATOM_ATOM, 0, 100000), NULL);
  if (prop_reply == NULL) {
    return false;
  }
  *is_fullscreen = false;
  xcb_atom_t* wm_state = (xcb_atom_t*)xcb_get_property_value(prop_reply);
  for (unsigned i = 0; i < prop_reply->value_len; ++i) {
    if (wm_state[i] == ATOM_NET_WM_STATE_FULLSCREEN) {
      *is_fullscreen = true;
    }
  }
  free(prop_reply);
  return true;
}

static void handle_moveresize_xevent(struct ow_target_window* target_info) {
  struct ow_window_bounds bounds;
  if (get_content_bounds(target_info->window_id, &bounds)) {
    struct ow_event e = {
      .type = OW_MOVERESIZE,
      .data.moveresize = {
        .bounds = bounds
      }
    };
    ow_emit_event(&e);
  }
}

static void handle_fullscreen_xevent(struct ow_target_window* target_info) {
  bool is_fullscreen;
  if (is_fullscreen_window(target_info->window_id, &is_fullscreen)) {
    if (is_fullscreen != target_info->is_fullscreen) {
      target_info->is_fullscreen = is_fullscreen;
      struct ow_event e = {
        .type = OW_FULLSCREEN,
        .data.fullscreen = {
          .is_fullscreen = target_info->is_fullscreen
        }
      };
      ow_emit_event(&e);
    }
  }
}

static void check_and_handle_window(xcb_window_t wid, struct ow_target_window* target_info) {
  if (target_info->window_id != XCB_WINDOW_NONE) {
    if (target_info->window_id != wid) {
      if (target_info->is_focused) {
        target_info->is_focused = false;
        struct ow_event e = { .type = OW_BLUR };
        ow_emit_event(&e);
      }

      if (target_info->is_destroyed) {
        target_info->window_id = XCB_WINDOW_NONE;

        target_info->is_destroyed = false;
        struct ow_event e = { .type = OW_DETACH };
        ow_emit_event(&e);
      }
    }
    else if (target_info->window_id == wid) {
      if (!target_info->is_focused) {
        target_info->is_focused = true;
        struct ow_event e = { .type = OW_FOCUS };
        ow_emit_event(&e);
      }
      return;
    }
  }

  char* title = NULL;
  if (!get_title(wid, &title) || title == NULL) {
    return;
  }
  int matched_index = -1;
  for (size_t i = 0; i < target_info->titles_count; i++) {
    if (target_info->titles[i] && strcmp(title, target_info->titles[i]) == 0) {
      matched_index = (int)i;
      break;
    }
  }
  free(title);
  if (matched_index < 0) {
    return;
  }

  if (target_info->window_id != XCB_WINDOW_NONE) {
    uint32_t mask[] = { XCB_EVENT_MASK_NO_EVENT };
    xcb_change_window_attributes(x_conn, target_info->window_id, XCB_CW_EVENT_MASK, mask);
  }

  target_info->window_id = wid;

  // listen for `_NET_WM_STATE` fullscreen and window move/resize/destroy
  uint32_t mask[] = { XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY };
  xcb_change_window_attributes(x_conn, target_info->window_id, XCB_CW_EVENT_MASK, mask);

  struct ow_event e = {
    .type = OW_ATTACH,
    .data.attach = {
      .has_access = -1,
      .is_fullscreen = -1,
      .title_index = matched_index,
    }
  };
  bool is_fullscreen;
  if (
    is_fullscreen_window(target_info->window_id, &is_fullscreen) &&
    get_content_bounds(target_info->window_id, &e.data.attach.bounds)
  ) {
    // Configure the hidden window before Electron maps it. Some compositors
    // otherwise keep the BrowserWindow's default 800x600 input region.
    update_overlay_bounds(&e.data.attach.bounds);
    if (is_fullscreen != target_info->is_fullscreen) {
      target_info->is_fullscreen = is_fullscreen;
      e.data.attach.is_fullscreen = is_fullscreen;
    }
    // emit OW_ATTACH
    ow_emit_event(&e);

    target_info->is_focused = true;
    e.type = OW_FOCUS;
    ow_emit_event(&e);
  } else {
    // something went wrong, did the target window die right after becoming active?
    target_info->window_id = XCB_WINDOW_NONE;
  }
}

static void free_titles(char** titles, size_t count) {
  if (titles == NULL) return;
  for (size_t i = 0; i < count; i++) {
    free(titles[i]);
  }
  free(titles);
}

// Runs on the worker: detaches the current target, then looks for a new one.
static void apply_queued_titles(void) {
  uv_mutex_lock(&target_mutex);
  bool pending = queued_titles.pending;
  char** titles = queued_titles.titles;
  size_t count = queued_titles.count;
  queued_titles.pending = false;
  queued_titles.titles = NULL;
  queued_titles.count = 0;
  uv_mutex_unlock(&target_mutex);
  if (!pending) return;

  if (target_info.window_id != XCB_WINDOW_NONE) {
    uint32_t mask[] = { XCB_EVENT_MASK_NO_EVENT };
    xcb_change_window_attributes(x_conn, target_info.window_id, XCB_CW_EVENT_MASK, mask);
    target_info.window_id = XCB_WINDOW_NONE;
    target_info.is_focused = false;
    target_info.is_destroyed = false;

    struct ow_event e = { .type = OW_DETACH };
    ow_emit_event(&e);
  }

  free_titles(target_info.titles, target_info.titles_count);
  target_info.titles = titles;
  target_info.titles_count = count;

  xcb_window_t active = get_active_window();
  if (active != XCB_WINDOW_NONE) {
    check_and_handle_window(active, &target_info);
  }
}

static void hook_proc(xcb_generic_event_t* generic_event) {
  if (generic_event->response_type == XCB_DESTROY_NOTIFY) {
    xcb_destroy_notify_event_t* event = (xcb_destroy_notify_event_t*)generic_event;
    if (event->window == target_info.window_id) {
      target_info.is_destroyed = true;
      check_and_handle_window(XCB_WINDOW_NONE, &target_info);
    }
    return;
  }
  if (generic_event->response_type == XCB_CONFIGURE_NOTIFY) {
    xcb_configure_notify_event_t* event = (xcb_configure_notify_event_t*)generic_event;
    if (event->window == target_info.window_id) {
      handle_moveresize_xevent(&target_info);
    }
    return;
  }
  if (generic_event->response_type == XCB_PROPERTY_NOTIFY) {
    xcb_property_notify_event_t* event = (xcb_property_notify_event_t*)generic_event;
    if (event->window == root && event->atom == ATOM_NET_ACTIVE_WINDOW) {
      xcb_window_t old_active = active_window;
      active_window = get_active_window();

      if (old_active != target_info.window_id) {
        uint32_t mask[] = { XCB_EVENT_MASK_NO_EVENT };
        xcb_change_window_attributes(x_conn, old_active, XCB_CW_EVENT_MASK, mask);
      }
      if (active_window != XCB_WINDOW_NONE && active_window != target_info.window_id) {
        // listen for `_NET_WM_NAME`
        uint32_t mask[] = { XCB_EVENT_MASK_PROPERTY_CHANGE };
        xcb_change_window_attributes(x_conn, active_window, XCB_CW_EVENT_MASK, mask);
      }
      check_and_handle_window(active_window, &target_info);
    } else if (event->window == target_info.window_id && event->atom == ATOM_NET_WM_STATE) {
      handle_fullscreen_xevent(&target_info);
    } else if (event->window == active_window && event->atom == ATOM_NET_WM_NAME) {
      check_and_handle_window(active_window, &target_info);
    }
    return;
  }
}

static void hook_thread(void* _arg) {
  x_conn = xcb_connect(NULL, NULL);
  if (xcb_connection_has_error(x_conn)) {
    fprintf(stderr, "[electron-overlay-window] xcb_connect failed\n");
    xcb_disconnect(x_conn);
    x_conn = NULL;
    return;
  }
  xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(x_conn)).data;
  root = screen->root;

  xcb_intern_atom_reply_t* atom_reply;
  atom_reply = xcb_intern_atom_reply(x_conn, xcb_intern_atom(x_conn, 0, strlen("_NET_ACTIVE_WINDOW"), "_NET_ACTIVE_WINDOW"), NULL);
  ATOM_NET_ACTIVE_WINDOW = atom_reply->atom;
  free(atom_reply);
  atom_reply = xcb_intern_atom_reply(x_conn, xcb_intern_atom(x_conn, 0, strlen("_NET_WM_NAME"), "_NET_WM_NAME"), NULL);
  ATOM_NET_WM_NAME = atom_reply->atom;
  free(atom_reply);
  atom_reply = xcb_intern_atom_reply(x_conn, xcb_intern_atom(x_conn, 0, strlen("UTF8_STRING"), "UTF8_STRING"), NULL);
  ATOM_UTF8_STRING = atom_reply->atom;
  free(atom_reply);
  atom_reply = xcb_intern_atom_reply(x_conn, xcb_intern_atom(x_conn, 0, strlen("_NET_WM_STATE"), "_NET_WM_STATE"), NULL);
  ATOM_NET_WM_STATE = atom_reply->atom;
  free(atom_reply);
  atom_reply = xcb_intern_atom_reply(x_conn, xcb_intern_atom(x_conn, 0, strlen("_NET_WM_STATE_FULLSCREEN"), "_NET_WM_STATE_FULLSCREEN"), NULL);
  ATOM_NET_WM_STATE_FULLSCREEN = atom_reply->atom;
  free(atom_reply);

  if (overlay_info.window_id != XCB_WINDOW_NONE) {
    // Electron window is created with `show: false`,
    // this override-redirect is being set before window is mapped.
    uint32_t values[] = {1};
    xcb_change_window_attributes(x_conn, overlay_info.window_id, XCB_CW_OVERRIDE_REDIRECT, values);
  }

  // listen for `_NET_ACTIVE_WINDOW` changes
  uint32_t mask[] = { XCB_EVENT_MASK_PROPERTY_CHANGE };
  xcb_change_window_attributes(x_conn, root, XCB_CW_EVENT_MASK, mask);

  active_window = get_active_window();
  if (active_window != XCB_WINDOW_NONE) {
    // listen for `_NET_WM_NAME`
    uint32_t mask[] = { XCB_EVENT_MASK_PROPERTY_CHANGE };
    xcb_change_window_attributes(x_conn, active_window, XCB_CW_EVENT_MASK, mask);
    check_and_handle_window(active_window, &target_info);
  }
  xcb_flush(x_conn);

  struct pollfd fds[] = {
    { .fd = stop_pipe[0], .events = POLLIN },
    { .fd = retarget_fd, .events = POLLIN },
    { .fd = xcb_get_file_descriptor(x_conn), .events = POLLIN },
  };
  for (;;) {
    // Check stop even when XCB already has buffered events, so a busy desktop
    // cannot starve shutdown. Only this worker disconnects the connection.
    int stopped = poll(fds, 1, 0);
    if (stopped > 0 || (stopped < 0 && errno != EINTR)) break;
    eventfd_t retargets;
    if (eventfd_read(retarget_fd, &retargets) == 0) {
      apply_queued_titles();
      xcb_flush(x_conn);
      continue;
    }
    xcb_generic_event_t* event = xcb_poll_for_event(x_conn);
    if (event) {
      event->response_type &= ~0x80;
      hook_proc(event);
      xcb_flush(x_conn);
      free(event);
      continue;
    }
    if (xcb_connection_has_error(x_conn)) break;
    if (poll(fds, 3, -1) < 0 && errno != EINTR) break;
  }
  xcb_disconnect(x_conn);
  x_conn = NULL;
}

void ow_start_hook(char** target_window_titles, size_t titles_count, void* overlay_window_id) {
  if (pipe2(stop_pipe, O_CLOEXEC) != 0) {
    fprintf(stderr, "[electron-overlay-window] shutdown pipe failed\n");
    return;
  }
  retarget_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (retarget_fd < 0) {
    fprintf(stderr, "[electron-overlay-window] retarget eventfd failed\n");
    close(stop_pipe[0]);
    close(stop_pipe[1]);
    stop_pipe[0] = stop_pipe[1] = -1;
    return;
  }
  uv_mutex_init(&target_mutex);
  target_info.titles = target_window_titles;
  target_info.titles_count = titles_count;
  if (overlay_window_id != NULL) {
    overlay_info.window_id = *((xcb_window_t*)overlay_window_id);
  }
  if (uv_thread_create(&hook_tid, hook_thread, NULL) == 0) {
    hook_started = true;
  } else {
    close(stop_pipe[0]);
    close(stop_pipe[1]);
    stop_pipe[0] = stop_pipe[1] = -1;
    close(retarget_fd);
    retarget_fd = -1;
    uv_mutex_destroy(&target_mutex);
  }
}

// Hands the titles to the worker, which takes ownership of them.
static void queue_titles(char** titles, size_t count) {
  if (!hook_started) {
    // Without a worker there is no target, and the next start sets its own titles.
    free_titles(titles, count);
    return;
  }
  uv_mutex_lock(&target_mutex);
  if (queued_titles.pending) {
    free_titles(queued_titles.titles, queued_titles.count);
  }
  queued_titles.pending = true;
  queued_titles.titles = titles;
  queued_titles.count = count;
  uv_mutex_unlock(&target_mutex);
  eventfd_write(retarget_fd, 1);
}

void ow_set_target_titles(char** titles, size_t count) {
  queue_titles(titles, count);
}

void ow_clear_target(void) {
  queue_titles(NULL, 0);
}

void ow_stop_hook(void) {
  if (!hook_started) return;
  hook_started = false;
  close(stop_pipe[1]);
  uv_thread_join(&hook_tid);
  close(stop_pipe[0]);
  stop_pipe[0] = stop_pipe[1] = -1;
  close(retarget_fd);
  retarget_fd = -1;
  // The worker has exited, so a later start begins without a stale target.
  free_titles(queued_titles.titles, queued_titles.count);
  queued_titles.pending = false;
  queued_titles.titles = NULL;
  queued_titles.count = 0;
  free_titles(target_info.titles, target_info.titles_count);
  target_info = (struct ow_target_window){ .window_id = XCB_WINDOW_NONE };
  uv_mutex_destroy(&target_mutex);
}

void ow_activate_overlay() {
  xcb_set_input_focus(x_conn, XCB_INPUT_FOCUS_PARENT, overlay_info.window_id, XCB_CURRENT_TIME);
  xcb_flush(x_conn);
}

void ow_focus_target() {
  xcb_set_input_focus(x_conn, XCB_INPUT_FOCUS_PARENT, target_info.window_id, XCB_CURRENT_TIME);
  xcb_flush(x_conn);
}
