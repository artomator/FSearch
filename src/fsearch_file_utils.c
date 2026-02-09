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

#define G_LOG_DOMAIN "fsearch-utils"

#include "fsearch_file_utils.h"
#include "fsearch_database_entry.h"
#include "fsearch_database_view.h"
#include "fsearch_limits.h"
#include "fsearch_string_utils.h"
#include "fsearch_ui_utils.h"

#ifndef __MACH__
#include <gio/gdesktopappinfo.h>
#endif

#include <glib/gi18n.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define GNOME_DESKTOP_USE_UNSTABLE_API
#include <libgnome-desktop/gnome-desktop-thumbnail.h>

const char *data_folder_name = "fsearch";

static void
launch_uris_ready(GObject *source_object, GAsyncResult *result, gpointer user_data);

static void
add_error_message_with_format(GString *error_messages, const char *description, const char *item_name, const char *reason) {
    if (!error_messages || !description || !item_name || !reason) {
        return;
    }
    g_autoptr(GString) error_message = g_string_new(NULL);
    g_string_printf(error_message, "%s \"%s\": %s", description, item_name, reason);
    g_string_append(error_messages, error_message->str);
    g_string_append_c(error_messages, '\n');
}

static void
add_error_message(GString *error_messages, const char *error_message) {
    if (!error_messages || !error_message) {
        return;
    }
    g_string_append(error_messages, error_message);
    g_string_append_c(error_messages, '\n');
}

void
fsearch_file_utils_init_data_dir_path(char *path, size_t len) {
    g_assert(path);
    g_assert(len >= 0);

    const gchar *xdg_data_dir = g_get_user_data_dir();
    snprintf(path, len, "%s/%s", xdg_data_dir, data_folder_name);
}

bool
fsearch_file_utils_create_dir(const char *path) {
    return !g_mkdir_with_parents(path, 0700);
}

bool
fsearch_file_utils_is_desktop_file(const char *path) {
    const char *uri_extension = fsearch_string_get_extension(path);
    if (uri_extension && !strcmp(uri_extension, "desktop")) {
        return true;
    }
    return false;
}

static gboolean
keyword_eval_cb(const GMatchInfo *info, GString *res, gpointer data) {
    g_autofree gchar *match = g_match_info_fetch(info, 0);
    if (!match) {
        return FALSE;
    }
    gchar *r = g_hash_table_lookup((GHashTable *)data, match);
    if (r) {
        g_string_append(res, r);
    }

    return FALSE;
}

static char *
build_folder_open_cmd(const char *path, const char *path_full, const char *cmd) {
    if (!path || !path_full) {
        return NULL;
    }
    g_autofree char *path_quoted = g_shell_quote(path);
    g_autofree char *path_full_quoted = g_shell_quote(path_full);

    // The following code is mostly based on the example code found here:
    // https://developer.gnome.org/glib/stable/glib-Perl-compatible-regular-expressions.html#g-regex-replace-eval
    //
    // Create hash table which hold all valid keywords as keys
    // and their replacements as values
    // All valid keywords are:
    // - {path_raw}
    //     The raw path of a file or folder. E.g. the path of /foo/bar is /foo
    // - {path_full_raw}
    //     The raw full path of a file or folder. E.g. the full path of /foo/bar
    //     is /foo/bar
    // - {path} and {path_full}
    //     Those are the same as {path_raw} and {path_full_raw} but they get
    //     properly escaped and quoted for the usage in shells. E.g. /foo/'bar
    //     becomes '/foo/'\''bar'

    g_autoptr(GHashTable) keywords = g_hash_table_new(g_str_hash, g_str_equal);
    g_hash_table_insert(keywords, "{path_raw}", (char *)path);
    g_hash_table_insert(keywords, "{path_full_raw}", (char *)path_full);
    g_hash_table_insert(keywords, "{path}", path_quoted);
    g_hash_table_insert(keywords, "{path_full}", path_full_quoted);

    // Regular expression which matches multiple words (and underscores)
    // surrounded with {}
    g_autoptr(GRegex) reg = g_regex_new("{[\\w]+}", 0, 0, NULL);
    // Replace all the matched keywords
    return g_regex_replace_eval(reg, cmd, -1, 0, 0, keyword_eval_cb, keywords, NULL);
}

static bool
file_remove_or_trash(const char *path, bool delete, GString *error_messages) {
    g_autoptr(GFile) file = g_file_new_for_path(path);
    if (!file) {
        add_error_message_with_format(error_messages,
                                      C_("Will be followed by the path of the file.", "Error when removing file"),
                                      path,
                                      _("Failed to get path"));
        return false;
    }
    g_autoptr(GError) error = NULL;
    if (delete) {
        g_file_delete(file, NULL, &error);
    }
    else {
        g_file_trash(file, NULL, &error);
    }

    if (error) {
        add_error_message(error_messages, error->message);
        return false;
    }
    return true;
}

bool
fsearch_file_utils_remove(const char *path, GString *error_messages) {
    return file_remove_or_trash(path, true, error_messages);
}

bool
fsearch_file_utils_trash(const char *path, GString *error_messages) {
    return file_remove_or_trash(path, false, error_messages);
}

// Structure to store files (`uris`) which should be opened with the application described by `app_info`
typedef struct {
    GAppInfo *app_info;
    GList *uris;
} FsearchFileUtilsLaunchUrisContext;

typedef struct {
    GQueue *launch_uris_ctx_queue;
    GQueue *path_queue;
    GAppLaunchContext *app_launch_context;
    GString *error_messages;
    bool launch_desktop_files;

    FsearchFileUtilsOpenCallback callback;
    gpointer callback_data;
} FsearchFileUtilsLaunchContext;

static void
launch_uris_context_free(FsearchFileUtilsLaunchUrisContext *ctx) {
    if (!ctx) {
        return;
    }
    g_clear_object(&ctx->app_info);
    g_list_free_full(g_steal_pointer(&ctx->uris), g_free);
    g_clear_pointer(&ctx, g_free);
}

static FsearchFileUtilsLaunchContext *
launch_context_new(GAppLaunchContext *app_launch_context,
                   bool launch_desktop_files,
                   FsearchFileUtilsOpenCallback callback,
                   gpointer callback_data) {
    g_return_val_if_fail(app_launch_context, NULL);
    g_return_val_if_fail(callback, NULL);

    FsearchFileUtilsLaunchContext *launch_ctx = g_new0(FsearchFileUtilsLaunchContext, 1);
    launch_ctx->app_launch_context = g_object_ref(app_launch_context);
    launch_ctx->launch_desktop_files = launch_desktop_files;
    launch_ctx->launch_uris_ctx_queue = g_queue_new();
    launch_ctx->path_queue = g_queue_new();
    launch_ctx->error_messages = g_string_new(NULL);
    launch_ctx->callback = callback;
    launch_ctx->callback_data = callback_data;
    return launch_ctx;
}

static void
launch_context_free(FsearchFileUtilsLaunchContext *ctx) {
    if (!ctx) {
        return;
    }

    g_string_free(g_steal_pointer(&ctx->error_messages), TRUE);
    g_queue_free_full(g_steal_pointer(&ctx->launch_uris_ctx_queue), (GDestroyNotify)launch_uris_context_free);
    g_queue_free_full(g_steal_pointer(&ctx->path_queue), (GDestroyNotify)g_free);
    g_clear_object(&ctx->app_launch_context);
    g_clear_pointer(&ctx, g_free);
}

static void
create_uris_launch_context(const char *content_type, GPtrArray *files, FsearchFileUtilsLaunchContext *ctx) {
    g_return_if_fail(content_type);
    g_return_if_fail(files);
    if (ctx->launch_desktop_files && g_strcmp0(content_type, "application/x-desktop") == 0) {
        // Desktop files which should launch their associated application need to be handled differently
        // The application information is not derived from the content type of the file, but from the desktop
        // file itself. So for each desktop file we get its own application information and don't pass any files
        // to it, because we only want to open the application.
        for (uint32_t i = 0; i < files->len; ++i) {
            GFile *file = g_ptr_array_index(files, i);
            g_autofree char *path = g_file_get_path(file);
            if (!path) {
                continue;
            }
#ifdef __MACH__
            GAppInfo *desktop_app_info =
                g_app_info_create_from_commandline("/usr/bin/open", NULL, G_APP_INFO_CREATE_NONE, NULL);
#else
            GDesktopAppInfo *desktop_app_info = g_desktop_app_info_new_from_filename(path);
#endif

            if (!desktop_app_info) {
                add_error_message_with_format(ctx->error_messages,
                                              C_("Will be followed by the file path.",
                                                 "Error when getting information from file"),
                                              path,
                                              _("Failed to get application information"));
                continue;
            }
            FsearchFileUtilsLaunchUrisContext *launch_uris_ctx = g_new0(FsearchFileUtilsLaunchUrisContext, 1);
            launch_uris_ctx->app_info = G_APP_INFO(desktop_app_info);
            launch_uris_ctx->uris = NULL;
            g_queue_push_tail(ctx->launch_uris_ctx_queue, launch_uris_ctx);
        }
        return;
    }

    GAppInfo *app_info = g_app_info_get_default_for_type(content_type, FALSE);
    if (!app_info) {
        add_error_message_with_format(ctx->error_messages,
                                      C_("Will be followed by the content type string.",
                                         "Error when getting information for content type"),
                                      content_type,
                                      _("No default application registered"));
        return;
    }

    FsearchFileUtilsLaunchUrisContext *launch_uris_ctx = g_new0(FsearchFileUtilsLaunchUrisContext, 1);
    launch_uris_ctx->app_info = g_steal_pointer(&app_info);

    for (uint32_t i = 0; i < files->len; ++i) {
        GFile *file = g_ptr_array_index(files, i);
        char *uri = g_file_get_uri(file);
        if (uri) {
            launch_uris_ctx->uris = g_list_append(launch_uris_ctx->uris, uri);
        }
    }
    g_queue_push_tail(ctx->launch_uris_ctx_queue, launch_uris_ctx);
}

static void
handle_callback(FsearchFileUtilsOpenCallback callback, gpointer callback_data, GString *error_message) {
    if (error_message->len == 0) {
        callback(TRUE, NULL, callback_data);
    }
    else {
        callback(FALSE, error_message->str, callback_data);
    }
}

static void
handle_queued_uris(FsearchFileUtilsLaunchContext *launch_ctx) {
    if (g_queue_is_empty(launch_ctx->launch_uris_ctx_queue)) {
        // All files were handled, either successfully or with errors
        handle_callback(launch_ctx->callback, launch_ctx->callback_data, launch_ctx->error_messages);
        g_clear_pointer(&launch_ctx, launch_context_free);
    }
    else {
        FsearchFileUtilsLaunchUrisContext *uris_ctx = g_queue_pop_head(launch_ctx->launch_uris_ctx_queue);

#if GLIB_CHECK_VERSION(2, 60, 0) && !defined(__MACH__)
        g_app_info_launch_uris_async(uris_ctx->app_info,
                                     uris_ctx->uris,
                                     launch_ctx->app_launch_context,
                                     NULL,
                                     launch_uris_ready,
                                     launch_ctx);
        g_clear_pointer(&uris_ctx, launch_uris_context_free);
#else
        g_autoptr(GError) error = NULL;
        g_app_info_launch_uris(uris_ctx->app_info, uris_ctx->uris, launch_ctx->app_launch_context, &error);
        if (error) {
            add_error_message(launch_ctx->error_messages, error->message);
        }
        g_clear_pointer(&uris_ctx, launch_uris_context_free);

        handle_queued_uris(launch_ctx);
#endif
    }
}

#if GLIB_CHECK_VERSION(2, 60, 0)
static void
launch_uris_ready(GObject *source_object, GAsyncResult *result, gpointer user_data) {
    FsearchFileUtilsLaunchContext *ctx = user_data;
    g_autoptr(GError) error = NULL;
    g_app_info_launch_uris_finish(G_APP_INFO(source_object), result, &error);

    if (error) {
        add_error_message(ctx->error_messages, error->message);
    }

    handle_queued_uris(ctx);
}
#endif

static void
collect_for_content_type(GHashTable *content_types, const char *path_full, GString *error_messages) {
    g_return_if_fail(path_full);
    g_return_if_fail(content_types);

    g_autoptr(GError) error = NULL;
    g_autofree char *content_type = fsearch_file_utils_get_content_type(path_full, &error);
    if (!content_type) {
        add_error_message(error_messages, error->message);
        return;
    }

    if (g_hash_table_contains(content_types, content_type)) {
        // This content type was already added to the hash table.
        // Add this file to the corresponding array.
        GPtrArray *uris = g_hash_table_lookup(content_types, content_type);
        if (uris) {
            g_ptr_array_add(uris, g_file_new_for_path(path_full));
        }
    }
    else {
        // This content type hasn't been handled before.
        // We create a new array to hold its files and add it to the hash table.
        GPtrArray *uris = g_ptr_array_new_with_free_func(g_object_unref);
        g_ptr_array_add(uris, g_file_new_for_path(path_full));
        g_hash_table_insert(content_types, g_strdup(content_type), uris);
    }
}

static bool
app_is_sandboxed(void) {
    static bool is_sandboxed = false;
    static gsize initialization_value = 0;

    if (g_once_init_enter(&initialization_value)) {
        g_auto(GStrv) env = g_get_environ();
        if (g_file_test("/.flatpak-info", G_FILE_TEST_EXISTS)) {
            is_sandboxed = true;
        }
        else if (g_environ_getenv(env, "SNAP")) {
            is_sandboxed = true;
        }

        g_once_init_leave(&initialization_value, 1);
    }
    return is_sandboxed;
}

static void
launch_default_for_uri_ready(GObject *source_object, GAsyncResult *result, gpointer user_data) {
    FsearchFileUtilsLaunchContext *launch_context = user_data;

    g_autoptr(GError) error = NULL;

    g_app_info_launch_default_for_uri_finish(result, &error);
    if (error) {
        add_error_message(launch_context->error_messages, error->message);
    }

    if (g_queue_is_empty(launch_context->path_queue)) {
        // All files have handled, either successfully or with errors
        handle_callback(launch_context->callback, launch_context->callback_data, launch_context->error_messages);
        g_clear_pointer(&launch_context, launch_context_free);
    }
    else {
        g_autofree char *uri = g_queue_pop_head(launch_context->path_queue);
        g_app_info_launch_default_for_uri_async(uri,
                                                launch_context->app_launch_context,
                                                NULL,
                                                launch_default_for_uri_ready,
                                                launch_context);
    }
}

static void
launch_default_for_path(GList *paths,
                        GAppLaunchContext *launch_context,
                        FsearchFileUtilsOpenCallback callback,
                        gpointer callback_data) {
    FsearchFileUtilsLaunchContext *open_default_ctx = launch_context_new(launch_context, false, callback, callback_data);

    for (GList *p = paths; p != NULL; p = p->next) {
        g_autoptr(GFile) file = g_file_new_for_path(p->data);
        char *uri = g_file_get_uri(file);
        if (uri) {
            g_queue_push_tail(open_default_ctx->path_queue, uri);
        }
    }

    g_autofree char *uri = g_queue_pop_head(open_default_ctx->path_queue);
    g_app_info_launch_default_for_uri_async(uri,
                                            launch_context,
                                            NULL,
                                            launch_default_for_uri_ready,
                                            g_steal_pointer(&open_default_ctx));
}

void
fsearch_file_utils_open_path_list(GList *paths,
                                  bool launch_desktop_files,
                                  GAppLaunchContext *app_launch_context,
                                  FsearchFileUtilsOpenCallback callback,
                                  gpointer callback_data) {
    g_return_if_fail(paths);

    if (app_is_sandboxed()) {
        g_debug("[open_path_list] FSearch is sandboxed. Ask the system to open the files for us.");
        return launch_default_for_path(paths, app_launch_context, callback, callback_data);
    }

    g_autoptr(GHashTable)
        content_types = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);

    g_autoptr(GString) error_messages = g_string_new(NULL);
    // Before opening any files, we first group them by their content type
    for (GList *p = paths; p != NULL; p = p->next) {
        char *path = p->data;
        collect_for_content_type(content_types, path, error_messages);
    }

    FsearchFileUtilsLaunchContext *launch_ctx =
        launch_context_new(app_launch_context, launch_desktop_files, callback, callback_data);

    if (error_messages->len > 0) {
        g_string_append(launch_ctx->error_messages, error_messages->str);
    }

    g_hash_table_foreach(content_types, (GHFunc)create_uris_launch_context, launch_ctx);

    if (!g_queue_is_empty(launch_ctx->launch_uris_ctx_queue)) {
        // This opens the uris asynchronously
        return handle_queued_uris(g_steal_pointer(&launch_ctx));
    }

    // We still have to handle the callback in case the queue of uris was empty
    handle_callback(launch_ctx->callback, launch_ctx->callback_data, launch_ctx->error_messages);
    g_clear_pointer(&launch_ctx, launch_context_free);
}

static bool
fsearch_file_utils_open_path_with_command(const char *path, const char *cmd, GString *error_message) {
    g_autoptr(GFile) file = g_file_new_for_path(path);
    g_autoptr(GFile) parent = g_file_get_parent(file);
    // If file has no parent it means it's the root directory.
    // We still want to open a folder, so we consider the root directory to be its own parent
    // and open it, instead of doing nothing or failing.
    g_autofree char *parent_path = g_file_get_path(parent ? parent : file);

    if (!parent_path) {
        add_error_message_with_format(error_message,
                                      C_("Will be followed by the path of the folder.",
                                         "Error when opening parent folder"),
                                      path,
                                      _("Failed to get parent path"));
        return false;
    }

    const char *error_description = C_("Will be followed by the path of the folder.", "Error while opening folder");
    g_autofree char *cmd_res = build_folder_open_cmd(path, path, cmd);
    if (!cmd_res) {
        add_error_message_with_format(error_message, error_description, path, _("Failed to build open command"));
        return false;
    }

    g_autoptr(GError) error = NULL;
    if (!g_spawn_command_line_async(cmd_res, &error)) {
        add_error_message(error_message, error->message);
        return false;
    }

    return true;
}

bool
fsearch_file_utils_open_path_list_with_command(GList *paths, const char *cmd, GString *error_message) {
    g_return_val_if_fail(cmd, false);
    g_return_val_if_fail(paths, false);

    for (GList *p = paths; p != NULL; p = p->next) {
        const char *path = p->data;
        fsearch_file_utils_open_path_with_command(path, cmd, error_message);
    }
    return true;
}

static gchar *
get_content_type_description(const gchar *name) {
    if (!name) {
        return NULL;
    }
    g_autofree gchar *content_type = g_content_type_guess(name, NULL, 0, NULL);
    if (!content_type) {
        return NULL;
    }
    return g_content_type_get_description(content_type);
}

gchar *
fsearch_file_utils_get_file_type_non_localized(const char *name, gboolean is_dir) {
    gchar *type = NULL;
    if (is_dir) {
        type = g_strdup("Folder");
    }
    else {
        type = get_content_type_description(name);
    }
    if (type == NULL) {
        type = g_strdup("Unknown Type");
    }
    return type;
}

gchar *
fsearch_file_utils_get_file_type(const char *name, gboolean is_dir) {
    gchar *type = NULL;
    if (is_dir) {
        type = g_strdup(_("Folder"));
    }
    else {
        type = get_content_type_description(name);
    }
    if (type == NULL) {
        type = g_strdup(_("Unknown Type"));
    }
    return type;
}

#define DEFAULT_FILE_ICON_NAME "application-octet-stream"

GIcon *
fsearch_file_utils_get_desktop_file_icon(const char *path) {
#ifdef __MACH__
    g_autoptr(GAppInfo) info = NULL;
#else
    g_autoptr(GAppInfo) info = (GAppInfo *)g_desktop_app_info_new_from_filename(path);
#endif

    if (!info) {
        goto default_icon;
    }

    GIcon *icon = g_app_info_get_icon(info);
    if (!icon) {
        goto default_icon;
    }

    return g_object_ref(icon);

default_icon:
    return g_themed_icon_new("application-x-executable");
}

// --- Async thumbnail generation infrastructure ---
typedef struct {
    char *uri;
    char *path;
    char *content_type;
    time_t mtime;
    GnomeDesktopThumbnailFactory *factory;
    GtkWidget *widget; // widget to redraw when done
} ThumbnailRequest;

static GThreadPool *thumbnail_pool = NULL;
static GHashTable *thumbnail_pending = NULL; // set of URIs already queued
static GMutex thumbnail_pending_mutex;
static GtkWidget *_thumbnail_redraw_widget = NULL;

void
fsearch_file_utils_set_thumbnail_redraw_widget(GtkWidget *widget) {
    _thumbnail_redraw_widget = widget;
}

static gboolean
thumbnail_redraw_idle(gpointer user_data) {
    GtkWidget *widget = GTK_WIDGET(user_data);
    if (widget && GTK_IS_WIDGET(widget) && gtk_widget_get_realized(widget)) {
        gtk_widget_queue_draw(widget);
    }
    // Reset the pending flag so next batch can schedule another redraw
    g_object_set_data(G_OBJECT(widget), "thumbnail-redraw-pending", GINT_TO_POINTER(0));
    return G_SOURCE_REMOVE;
}

static void
schedule_debounced_redraw(GtkWidget *widget) {
    if (!widget || !GTK_IS_WIDGET(widget))
        return;
    // Only schedule one redraw per debounce window (150ms)
    if (GPOINTER_TO_INT(g_object_get_data(G_OBJECT(widget), "thumbnail-redraw-pending"))) {
        return; // already have a pending redraw
    }
    g_object_set_data(G_OBJECT(widget), "thumbnail-redraw-pending", GINT_TO_POINTER(1));
    // Use g_idle_add to schedule the timeout on the main thread safely if needed,
    // but g_timeout_add is already main loop attached.
    // However, we should ensure widget stays alive during the timeout.
    g_timeout_add(150, thumbnail_redraw_idle, widget);
}

static void
thumbnail_generate_worker(gpointer data, gpointer user_data) {
    (void)user_data;
    ThumbnailRequest *req = (ThumbnailRequest *)data;

    GdkPixbuf *pixbuf = NULL;

    // For image types, load directly via GdkPixbuf (much more reliable than
    // gnome_desktop_thumbnail_factory_generate_thumbnail which requires
    // registered thumbnailers that may not exist for all sizes).
    if (req->content_type && g_str_has_prefix(req->content_type, "image/")) {
        pixbuf = gdk_pixbuf_new_from_file_at_scale(req->path, 1024, 1024, TRUE, NULL);
    }
    else {
        // For non-image types, try the factory (videos, PDFs, etc.)
        pixbuf = gnome_desktop_thumbnail_factory_generate_thumbnail(req->factory, req->uri, req->content_type, NULL, NULL);
    }

    if (pixbuf) {
        gnome_desktop_thumbnail_factory_save_thumbnail(req->factory, pixbuf, req->uri, req->mtime, NULL, NULL);
        g_object_unref(pixbuf);
    }
    else {
        // Thumbnail generation failed, but no warning needed for debug
    }

    // Remove from pending set
    g_mutex_lock(&thumbnail_pending_mutex);
    if (thumbnail_pending) {
        g_hash_table_remove(thumbnail_pending, req->uri);
    }
    g_mutex_unlock(&thumbnail_pending_mutex);

    // Schedule debounced redraw on main thread
    if (req->widget) {
        // Pass ownership of the widget reference to the idle callback's notify function
        g_idle_add_full(G_PRIORITY_LOW, (GSourceFunc)schedule_debounced_redraw, req->widget, g_object_unref);
    }

    g_free(req->uri);
    g_free(req->path);
    g_free(req->content_type);
    g_free(req);
}

static void
ensure_thumbnail_pool(void) {
    if (!thumbnail_pool) {
        int num_threads = (int)g_get_num_processors();
        if (num_threads < 2)
            num_threads = 2;
        thumbnail_pool = g_thread_pool_new(thumbnail_generate_worker, NULL, num_threads, FALSE, NULL);
        thumbnail_pending = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    }
}

static void
queue_thumbnail_generation(GnomeDesktopThumbnailFactory *factory,
                           const char *uri,
                           const char *path,
                           const char *content_type,
                           time_t mtime,
                           GtkWidget *widget) {
    ensure_thumbnail_pool();

    g_mutex_lock(&thumbnail_pending_mutex);
    if (g_hash_table_contains(thumbnail_pending, uri)) {
        g_mutex_unlock(&thumbnail_pending_mutex);
        return; // already queued
    }
    g_hash_table_add(thumbnail_pending, g_strdup(uri));
    g_mutex_unlock(&thumbnail_pending_mutex);

    ThumbnailRequest *req = g_new0(ThumbnailRequest, 1);
    req->uri = g_strdup(uri);
    req->path = g_strdup(path);
    req->content_type = g_strdup(content_type);
    req->mtime = mtime;
    req->factory = factory;
    req->factory = factory;
    req->widget = widget ? g_object_ref(widget) : NULL;

    g_thread_pool_push(thumbnail_pool, req, NULL);
}

// --- Pre-generate thumbnails for visible viewport + buffer ---
typedef struct {
    FsearchDatabaseView *db_view;
    GnomeDesktopThumbnailFactory *factory;
    GtkWidget *widget;
    uint32_t start_idx;
    uint32_t end_idx;
    uint32_t current_idx;
} PregenContext;

static gboolean
pregen_thumbnails_idle(gpointer user_data) {
    PregenContext *ctx = (PregenContext *)user_data;
    if (!ctx->db_view || !ctx->factory) {
        g_free(ctx);
        return G_SOURCE_REMOVE;
    }

    // Process a batch of 200 entries per idle call
    uint32_t batch_end = MIN(ctx->current_idx + 200, ctx->end_idx);

    db_view_lock(ctx->db_view);
    for (uint32_t i = ctx->current_idx; i < batch_end; i++) {
        if (db_view_entry_get_type_for_idx(ctx->db_view, i) == DATABASE_ENTRY_TYPE_FOLDER) {
            continue;
        }
        GString *path_str = db_view_entry_get_path_full_for_idx(ctx->db_view, i);
        if (!path_str) {
            continue;
        }
        GString *name_str = db_view_entry_get_name_for_idx(ctx->db_view, i);
        time_t mtime = db_view_entry_get_mtime_for_idx(ctx->db_view, i);

        g_autofree char *uri = g_filename_to_uri(path_str->str, NULL, NULL);
        g_autofree char *content_type = name_str ? g_content_type_guess(name_str->str, NULL, 0, NULL) : NULL;

        if (uri && content_type) {
            // Check if thumbnail already exists
            char *thumbnail_path = gnome_desktop_thumbnail_factory_lookup(ctx->factory, uri, mtime);
            if (!thumbnail_path) {
                if (gnome_desktop_thumbnail_factory_can_thumbnail(ctx->factory, uri, content_type, mtime)) {
                    queue_thumbnail_generation(ctx->factory, uri, path_str->str, content_type, mtime, ctx->widget);
                }
            }
            else {
                g_free(thumbnail_path);
            }
        }

        g_string_free(path_str, TRUE);
        if (name_str)
            g_string_free(name_str, TRUE);
    }
    db_view_unlock(ctx->db_view);

    ctx->current_idx = batch_end;
    if (ctx->current_idx >= ctx->end_idx) {
        g_free(ctx);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

void
fsearch_file_utils_pregenerate_thumbnails(FsearchDatabaseView *db_view, gpointer thumbnail_factory) {
    // Only pre-generate thumbnails for the initially visible rows (approx first 100)
    // to avoid freezing the UI iterating over millions of results.
    // Additional thumbnails are generated on-demand via guess_icon during rendering.
    fsearch_file_utils_pregenerate_thumbnails_for_range(db_view, thumbnail_factory, 0, 100);
}

void
fsearch_file_utils_pregenerate_thumbnails_for_range(FsearchDatabaseView *db_view,
                                                    gpointer thumbnail_factory,
                                                    uint32_t viewport_start,
                                                    uint32_t viewport_end) {
    if (!db_view || !thumbnail_factory) {
        return;
    }
    ensure_thumbnail_pool();

    uint32_t total = db_view_get_num_entries(db_view);
    if (total == 0) {
        return;
    }

    // Buffer: 50 tiles before and after viewport
    uint32_t buffer = 50;
    uint32_t start = (viewport_start > buffer) ? viewport_start - buffer : 0;
    uint32_t end = (viewport_end == 0) ? total : MIN(viewport_end + buffer, total);

    PregenContext *ctx = g_new0(PregenContext, 1);
    ctx->db_view = db_view;
    ctx->factory = GNOME_DESKTOP_THUMBNAIL_FACTORY(thumbnail_factory);
    ctx->widget = _thumbnail_redraw_widget;
    ctx->start_idx = start;
    ctx->end_idx = end;
    ctx->current_idx = start;

    g_idle_add(pregen_thumbnails_idle, ctx);
}
// --- End async thumbnail generation ---

GIcon *
fsearch_file_utils_guess_icon(const char *name, const char *path, bool is_dir, gpointer thumbnail_factory, time_t mtime) {
    if (is_dir) {
        return g_themed_icon_new("folder");
    }

    if (fsearch_file_utils_is_desktop_file(name)) {
        return fsearch_file_utils_get_desktop_file_icon(path);
    }

    g_autofree gchar *content_type = g_content_type_guess(name, NULL, 0, NULL);

    if (thumbnail_factory && content_type) {
        GnomeDesktopThumbnailFactory *factory = GNOME_DESKTOP_THUMBNAIL_FACTORY(thumbnail_factory);
        g_autofree char *uri = g_filename_to_uri(path, NULL, NULL);
        if (uri) {
            // Only look up existing thumbnails — never generate during draw
            char *thumbnail_path = gnome_desktop_thumbnail_factory_lookup(factory, uri, mtime);
            if (thumbnail_path) {
                GIcon *icon = g_icon_new_for_string(thumbnail_path, NULL);
                g_free(thumbnail_path);
                if (icon)
                    return icon;
            }
            else {
                // No cached thumbnail — always queue async generation.
                // We bypass can_thumbnail() because it may return false when no
                // thumbnailer is registered for XXLARGE, even though we handle
                // images natively via GdkPixbuf.
                queue_thumbnail_generation(factory, uri, path, content_type, mtime, _thumbnail_redraw_widget);
            }
        }
    }

    if (!content_type) {
        return g_themed_icon_new(DEFAULT_FILE_ICON_NAME);
    }

    GIcon *icon = g_content_type_get_icon(content_type);

    return icon ? icon : g_themed_icon_new(DEFAULT_FILE_ICON_NAME);
}

GIcon *
fsearch_file_utils_get_icon_for_path(const char *path) {
    g_autoptr(GFile) g_file = g_file_new_for_path(path);
    if (!g_file) {
        return g_themed_icon_new("edit-delete");
    }

    g_autoptr(GFileInfo) file_info = g_file_query_info(g_file, "standard::icon", 0, NULL, NULL);
    if (!file_info) {
        return g_themed_icon_new("edit-delete");
    }

    GIcon *icon = g_file_info_get_icon(file_info);
    return g_object_ref(icon);
}

char *
fsearch_file_utils_get_size_formatted(off_t size, bool show_base_2_units) {
    if (show_base_2_units) {
        return g_format_size_full(size, G_FORMAT_SIZE_IEC_UNITS);
    }
    else {
        return g_format_size_full(size, G_FORMAT_SIZE_DEFAULT);
    }
}

char *
fsearch_file_utils_get_content_type(const char *path, GError **error) {
    g_assert(path);
    g_autoptr(GFile) file = g_file_new_for_path(path);
    g_autoptr(GFileInfo)
        info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE, G_FILE_QUERY_INFO_NONE, NULL, error);
    if (!info) {
        return NULL;
    }
    const char *content_type = g_file_info_get_content_type(info);
    return content_type ? g_strdup(content_type) : NULL;
}

GIcon *
fsearch_file_utils_get_thumbnail_icon(const char *path) {
    g_autoptr(GFile) g_file = g_file_new_for_path(path);
    if (!g_file) {
        return NULL;
    }

    g_autoptr(GFileInfo) file_info = g_file_query_info(g_file, "thumbnail::path", 0, NULL, NULL);
    if (!file_info) {
        return NULL;
    }

    const char *thumbnail = g_file_info_get_attribute_byte_string(file_info, "thumbnail::path");
    if (!thumbnail) {
        return NULL;
    }

    return g_icon_new_for_string(thumbnail, NULL);
}
