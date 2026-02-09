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

#pragma once

#include <glib.h>
#include <stdbool.h>

typedef struct FsearchMonitor FsearchMonitor;

// Callback invoked on the main thread when filesystem changes are detected
// (after debounce period). changed_dirs is a GList of g_strdup'd paths.
// The callback takes ownership of the list and must free it.
typedef void (*FsearchMonitorCallback)(GList *changed_dirs, gpointer user_data);

// Create a new filesystem monitor.
// callback: called on the main thread when changes are detected
// debounce_ms: milliseconds to wait after last event before triggering callback
FsearchMonitor *
fsearch_monitor_new(FsearchMonitorCallback callback, gpointer user_data, guint debounce_ms);

// Add a single inotify watch for a directory path.
bool
fsearch_monitor_add_path(FsearchMonitor *monitor, const char *path);

// Filter function to determine if a directory should be watched.
// Returns true if the path should be watched, false if it should be skipped.
typedef bool (*FsearchMonitorFilterFunc)(const char *path, gpointer user_data);

// Recursively add inotify watches for a directory and all subdirectories.
// Used to set up watches after loading a database from cache.
// filter_func: optional callback to filter directories (e.g. exclude hidden/ignored)
// filter_data: user data passed to filter_func
void
fsearch_monitor_add_path_recursive(FsearchMonitor *monitor,
                                   const char *path,
                                   FsearchMonitorFilterFunc filter_func,
                                   gpointer filter_data);

// Remove all watches and prepare for a fresh scan.
// Call before starting a new db_scan.
void
fsearch_monitor_clear(FsearchMonitor *monitor);

// Start the monitor reader thread.
void
fsearch_monitor_start(FsearchMonitor *monitor);

// Stop the monitor reader thread.
void
fsearch_monitor_stop(FsearchMonitor *monitor);

// Free all resources.
void
fsearch_monitor_free(FsearchMonitor *monitor);
