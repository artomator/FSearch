/*
   FSearch - A fast file search utility
   Copyright © 2020 Christian Boxdörfer

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 2 of the License, or
   (at your option) any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, see <http://www.gnu.org/licenses/>.
   */

#include "fsearch_monitor.h"

#include <fcntl.h>

#include <dirent.h>
#include <errno.h>
#include <glib.h>
#include <poll.h>
#include <sys/inotify.h>
#include <unistd.h>

// inotify events we care about
#define MONITOR_EVENTS (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_CLOSE_WRITE | IN_DELETE_SELF)

struct FsearchMonitor {
    int inotify_fd;

    // Map: watch descriptor (int) -> path (char*).
    // Protected by mutex (writes from scan thread, reads from reader thread).
    GHashTable *wd_to_path;
    GMutex mutex;

    // Reader thread
    GThread *reader_thread;
    volatile gint running; // atomic flag

    // Pipe to signal reader thread to stop
    int stop_pipe[2];

    // Debounce
    guint debounce_ms;
    guint debounce_source_id;
    GMutex debounce_mutex;

    // Collected changed directory paths (GHashTable as string set).
    // Protected by debounce_mutex.
    GHashTable *pending_changed_dirs;

    // Callback
    FsearchMonitorCallback callback;
    gpointer user_data;
};

// Forward declarations
static gpointer
monitor_reader_thread(gpointer data);

FsearchMonitor *
fsearch_monitor_new(FsearchMonitorCallback callback, gpointer user_data, guint debounce_ms) {
    FsearchMonitor *monitor = g_new0(FsearchMonitor, 1);

    monitor->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (monitor->inotify_fd < 0) {
        g_warning("[monitor] Failed to initialize inotify: %s", g_strerror(errno));
        g_free(monitor);
        return NULL;
    }

    if (pipe2(monitor->stop_pipe, O_NONBLOCK | O_CLOEXEC) < 0) {
        g_warning("[monitor] Failed to create pipe: %s", g_strerror(errno));
        close(monitor->inotify_fd);
        g_free(monitor);
        return NULL;
    }

    monitor->wd_to_path = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    g_mutex_init(&monitor->mutex);
    g_mutex_init(&monitor->debounce_mutex);
    monitor->pending_changed_dirs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    monitor->callback = callback;
    monitor->user_data = user_data;
    monitor->debounce_ms = debounce_ms;
    monitor->debounce_source_id = 0;

    g_atomic_int_set(&monitor->running, 0);

    g_warning("[monitor] Created (inotify_fd=%d, debounce=%ums)", monitor->inotify_fd, debounce_ms);

    return monitor;
}

bool
fsearch_monitor_add_path(FsearchMonitor *monitor, const char *path) {
    if (!monitor || monitor->inotify_fd < 0 || !path) {
        return false;
    }

    int wd = inotify_add_watch(monitor->inotify_fd, path, MONITOR_EVENTS);
    if (wd < 0) {
        // Don't warn on ENOSPC (too many watches) — it's a known limitation
        if (errno != ENOSPC) {
            g_debug("[monitor] Failed to watch %s: %s", path, g_strerror(errno));
        }
        else {
            static bool warned_once = false;
            if (!warned_once) {
                g_warning("[monitor] inotify watch limit reached. Increase /proc/sys/fs/inotify/max_user_watches");
                warned_once = true;
            }
        }
        return false;
    }

    g_mutex_lock(&monitor->mutex);
    g_hash_table_insert(monitor->wd_to_path, GINT_TO_POINTER(wd), g_strdup(path));
    g_mutex_unlock(&monitor->mutex);

    return true;
}

void
fsearch_monitor_add_path_recursive(FsearchMonitor *monitor,
                                   const char *path,
                                   FsearchMonitorFilterFunc filter_func,
                                   gpointer filter_data) {
    if (!monitor || !path) {
        return;
    }

    // Check filter before adding watch
    if (filter_func && !filter_func(path, filter_data)) {
        // g_debug("[monitor] Skipped excluded path: %s", path);
        return;
    }

    // Add watch for this directory
    fsearch_monitor_add_path(monitor, path);

    // Open and iterate subdirectories
    DIR *dir = opendir(path);
    if (!dir) {
        return;
    }

    struct dirent *dent;
    while ((dent = readdir(dir))) {
        if (dent->d_name[0] == '.' && (dent->d_name[1] == '\0' || (dent->d_name[1] == '.' && dent->d_name[2] == '\0'))) {
            continue;
        }

        // Only recurse into directories
        if (dent->d_type == DT_DIR) {
            g_autofree char *child_path = g_build_filename(path, dent->d_name, NULL);
            fsearch_monitor_add_path_recursive(monitor, child_path, filter_func, filter_data);
        }
        else if (dent->d_type == DT_UNKNOWN) {
            // Some filesystems don't support d_type, fall back to stat
            g_autofree char *child_path = g_build_filename(path, dent->d_name, NULL);
            if (g_file_test(child_path, G_FILE_TEST_IS_DIR)) {
                fsearch_monitor_add_path_recursive(monitor, child_path, filter_func, filter_data);
            }
        }
    }

    closedir(dir);
}

void
fsearch_monitor_clear(FsearchMonitor *monitor) {
    if (!monitor) {
        return;
    }

    g_mutex_lock(&monitor->mutex);

    // Instead of removing watches one by one (O(n) syscalls, very slow with 500k+ watches),
    // close the old inotify fd and create a new one — this instantly removes all watches.
    close(monitor->inotify_fd);
    monitor->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (monitor->inotify_fd < 0) {
        g_warning("[monitor] Failed to recreate inotify fd: %s", g_strerror(errno));
    }
    g_hash_table_remove_all(monitor->wd_to_path);

    g_mutex_unlock(&monitor->mutex);

    // Cancel any pending debounce
    g_mutex_lock(&monitor->debounce_mutex);
    if (monitor->debounce_source_id != 0) {
        g_source_remove(monitor->debounce_source_id);
        monitor->debounce_source_id = 0;
    }
    g_mutex_unlock(&monitor->debounce_mutex);

    g_warning("[monitor] Cleared all watches (fd recreated)");
}

static gboolean
debounce_fire_cb(gpointer user_data) {
    FsearchMonitor *monitor = user_data;

    g_mutex_lock(&monitor->debounce_mutex);
    monitor->debounce_source_id = 0;
    // Steal the collected changed dirs
    GHashTable *dirs = monitor->pending_changed_dirs;
    monitor->pending_changed_dirs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_mutex_unlock(&monitor->debounce_mutex);

    // Convert hash set to GList
    GList *changed_list = g_hash_table_get_keys(dirs);
    // Steal keys so they aren't freed when we destroy the table
    g_hash_table_steal_all(dirs);
    g_hash_table_unref(dirs);

    g_debug("[monitor] Debounce fired — %u changed dirs", g_list_length(changed_list));

    if (monitor->callback && changed_list) {
        monitor->callback(changed_list, monitor->user_data);
    }
    else {
        g_list_free_full(changed_list, g_free);
    }

    return G_SOURCE_REMOVE;
}

static void
schedule_debounced_update(FsearchMonitor *monitor) {
    g_mutex_lock(&monitor->debounce_mutex);

    // Reset the debounce timer
    if (monitor->debounce_source_id != 0) {
        g_source_remove(monitor->debounce_source_id);
    }
    monitor->debounce_source_id = g_timeout_add(monitor->debounce_ms, debounce_fire_cb, monitor);

    g_mutex_unlock(&monitor->debounce_mutex);
}

static gpointer
monitor_reader_thread(gpointer data) {
    FsearchMonitor *monitor = data;

    // Buffer for inotify events
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));

    struct pollfd fds[2];
    fds[0].fd = monitor->inotify_fd;
    fds[0].events = POLLIN;
    fds[1].fd = monitor->stop_pipe[0];
    fds[1].events = POLLIN;

    g_debug("[monitor] Reader thread started (inotify_fd=%d)", monitor->inotify_fd);

    while (g_atomic_int_get(&monitor->running)) {
        int ret = poll(fds, 2, 1000); // 1s timeout so we can check 'running'
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            g_warning("[monitor] poll error: %s", g_strerror(errno));
            break;
        }

        if (ret == 0) {
            // Timeout — just re-check running flag
            continue;
        }

        // Check stop signal
        if (fds[1].revents & POLLIN) {
            g_debug("[monitor] Reader thread received stop signal");
            break;
        }

        // Read inotify events
        if (fds[0].revents & POLLIN) {
            bool got_relevant_event = false;

            while (true) {
                ssize_t len = read(monitor->inotify_fd, buf, sizeof(buf));
                if (len <= 0) {
                    break;
                }

                const char *ptr = buf;
                while (ptr < buf + len) {
                    const struct inotify_event *event = (const struct inotify_event *)ptr;

                    // Look up which directory this event belongs to
                    g_mutex_lock(&monitor->mutex);
                    const char *dir_path = g_hash_table_lookup(monitor->wd_to_path, GINT_TO_POINTER(event->wd));
                    char *dir_path_copy = dir_path ? g_strdup(dir_path) : NULL;
                    g_mutex_unlock(&monitor->mutex);

                    // For new directories, add a watch automatically
                    if ((event->mask & IN_CREATE) && (event->mask & IN_ISDIR) && event->len > 0
                        && g_atomic_int_get(&monitor->running)) {
                        if (dir_path_copy) {
                            g_autofree char *new_dir = g_build_filename(dir_path_copy, event->name, NULL);
                            fsearch_monitor_add_path(monitor, new_dir);
                        }
                    }

                    // If a watched directory was deleted, remove it
                    if (event->mask & IN_DELETE_SELF) {
                        g_mutex_lock(&monitor->mutex);
                        g_hash_table_remove(monitor->wd_to_path, GINT_TO_POINTER(event->wd));
                        g_mutex_unlock(&monitor->mutex);
                    }

                    // Record the changed directory for targeted rescan
                    if (dir_path_copy) {
                        g_mutex_lock(&monitor->debounce_mutex);
                        // g_hash_table_add takes ownership of the key
                        g_hash_table_add(monitor->pending_changed_dirs, dir_path_copy);
                        g_mutex_unlock(&monitor->debounce_mutex);
                        got_relevant_event = true;
                    }
                    else {
                        g_free(dir_path_copy);
                        got_relevant_event = true;
                    }

                    ptr += sizeof(struct inotify_event) + event->len;
                }
            }

            if (got_relevant_event) {
                schedule_debounced_update(monitor);
            }
        }
    }

    g_debug("[monitor] Reader thread exiting");
    return NULL;
}

void
fsearch_monitor_start(FsearchMonitor *monitor) {
    if (!monitor || g_atomic_int_get(&monitor->running)) {
        return;
    }

    // Drain any pending inotify events that accumulated while stopped
    // (e.g. from db_save writing to a watched directory, or from
    // the recursive directory walk during watch setup).
    // Without this drain, the reader thread would immediately see old
    // events and trigger another rescan → infinite loop.
    {
        char drain_buf[4096];
        while (read(monitor->inotify_fd, drain_buf, sizeof(drain_buf)) > 0) {
        }
    }

    g_atomic_int_set(&monitor->running, 1);
    monitor->reader_thread = g_thread_new("fsearch-monitor", monitor_reader_thread, monitor);

    g_mutex_lock(&monitor->mutex);
    guint num_watches = g_hash_table_size(monitor->wd_to_path);
    g_mutex_unlock(&monitor->mutex);

    g_warning("[monitor] Started with %u watches", num_watches);
}

void
fsearch_monitor_stop(FsearchMonitor *monitor) {
    if (!monitor || !g_atomic_int_get(&monitor->running)) {
        return;
    }

    g_atomic_int_set(&monitor->running, 0);

    // Signal the reader thread to wake up and exit
    char c = 'x';
    if (write(monitor->stop_pipe[1], &c, 1) < 0) {
        g_warning("[monitor] Failed to write to stop pipe: %s", g_strerror(errno));
    }

    if (monitor->reader_thread) {
        g_thread_join(monitor->reader_thread);
        monitor->reader_thread = NULL;
    }

    // Drain the stop pipe for potential reuse (pipe is O_NONBLOCK)
    char drain;
    while (read(monitor->stop_pipe[0], &drain, 1) > 0) {
    }

    g_debug("[monitor] Stopped");
}

void
fsearch_monitor_free(FsearchMonitor *monitor) {
    if (!monitor) {
        return;
    }

    fsearch_monitor_stop(monitor);
    fsearch_monitor_clear(monitor);

    if (monitor->inotify_fd >= 0) {
        close(monitor->inotify_fd);
    }
    close(monitor->stop_pipe[0]);
    close(monitor->stop_pipe[1]);

    g_clear_pointer(&monitor->wd_to_path, g_hash_table_destroy);
    g_clear_pointer(&monitor->pending_changed_dirs, g_hash_table_destroy);
    g_mutex_clear(&monitor->mutex);
    g_mutex_clear(&monitor->debounce_mutex);

    g_free(monitor);
}
