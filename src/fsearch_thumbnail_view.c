/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include "fsearch_thumbnail_view.h"

#ifdef HAVE_GNOME_DESKTOP_THUMBNAILS
#define GNOME_DESKTOP_USE_UNSTABLE_API
#include <libgnome-desktop/gnome-desktop-thumbnail.h>
#endif
#include <glib/gi18n.h>

#define PAGE_SIZE 120
#define PAGE_LOAD_INTERVAL_MS 25

enum {
    COLUMN_NAME,
    COLUMN_PATH,
    COLUMN_ICON,
    COLUMN_PREVIEW,
    COLUMN_PIXBUF,
    COLUMN_PENDING,
    NUM_COLUMNS,
};

typedef struct {
    char *path;
    GtkTreeRowReference *row;
    GWeakRef view;
} ThumbnailRequest;

struct _FsearchThumbnailView {
    GtkBox parent_instance;

    FsearchDatabase *db;
    GObject *factory;
    GtkListStore *model;
    GtkWidget *scroller;
    GtkIconView *icons;
    GtkCellRenderer *image_renderer;
    GtkCellRenderer *name_renderer;
    GtkWidget *navigation;
    GtkWidget *previous;
    GtkWidget *next;
    GtkWidget *position;
    GCancellable *page_cancellable;

    guint view_id;
    guint count;
    guint start;
    guint loaded;
    guint load_source;
    guint thumbnail_source;
    gint size;
    gboolean rebuilding;
    gboolean restored_selection;
    gboolean dirty;
};

G_DEFINE_TYPE(FsearchThumbnailView, fsearch_thumbnail_view, GTK_TYPE_BOX)

static void
thumbnail_request_free(ThumbnailRequest *request) {
    gtk_tree_row_reference_free(request->row);
    g_weak_ref_clear(&request->view);
    g_free(request->path);
    g_free(request);
}

static void
load_thumbnail(GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable) {
    const ThumbnailRequest *request = task_data;
    g_autoptr(GFile) file = g_file_new_for_path(request->path);
    g_autoptr(GFileInfo) info = g_file_query_info(file,
                                                G_FILE_ATTRIBUTE_STANDARD_TYPE ","
                                                G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE ","
                                                G_FILE_ATTRIBUTE_TIME_MODIFIED,
                                                G_FILE_QUERY_INFO_NONE,
                                                cancellable,
                                                NULL);
    if (!info || g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR) {
        g_task_return_pointer(task, NULL, NULL);
        return;
    }

    const char *mime_type = g_file_info_get_content_type(info);
    g_autoptr(GdkPixbuf) thumbnail = NULL;
#ifdef HAVE_GNOME_DESKTOP_THUMBNAILS
    GnomeDesktopThumbnailFactory *factory = GNOME_DESKTOP_THUMBNAIL_FACTORY(source);
    const time_t mtime = g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
    g_autofree char *uri = g_file_get_uri(file);
    g_autofree char *cached = gnome_desktop_thumbnail_factory_lookup(factory, uri, mtime);

    if (cached) {
        thumbnail = gdk_pixbuf_new_from_file_at_scale(cached,
                                                         FSEARCH_MAX_THUMBNAIL_SIZE,
                                                         FSEARCH_MAX_THUMBNAIL_SIZE,
                                                         TRUE,
                                                         NULL);
    }
    if (!thumbnail && mime_type && !g_cancellable_is_cancelled(cancellable)
        && gnome_desktop_thumbnail_factory_can_thumbnail(factory, uri, mime_type, mtime)) {
        thumbnail = gnome_desktop_thumbnail_factory_generate_thumbnail(factory, uri, mime_type, cancellable, NULL);
        if (thumbnail) {
            gnome_desktop_thumbnail_factory_save_thumbnail(factory, thumbnail, uri, mtime, cancellable, NULL);
        }
    }

#endif

    // Local images can still be displayed when a desktop thumbnail service is unavailable.
    if (!thumbnail && mime_type && g_str_has_prefix(mime_type, "image/") && !g_cancellable_is_cancelled(cancellable)) {
        g_autoptr(GFileInputStream) stream = g_file_read(file, cancellable, NULL);
        if (stream) {
            thumbnail = gdk_pixbuf_new_from_stream_at_scale(G_INPUT_STREAM(stream),
                                                            FSEARCH_MAX_THUMBNAIL_SIZE,
                                                            FSEARCH_MAX_THUMBNAIL_SIZE,
                                                            TRUE,
                                                            cancellable,
                                                            NULL);
            if (thumbnail) {
                GdkPixbuf *oriented = gdk_pixbuf_apply_embedded_orientation(thumbnail);
                g_set_object(&thumbnail, oriented);
                g_object_unref(oriented);
            }
        }
    }

    g_task_return_pointer(task, g_steal_pointer(&thumbnail), g_object_unref);
}

static GdkPixbuf *
scale_thumbnail(GdkPixbuf *preview, gint size) {
    const gint width = gdk_pixbuf_get_width(preview);
    const gint height = gdk_pixbuf_get_height(preview);
    const gint longest = MAX(width, height);
    if (longest <= size) {
        return g_object_ref(preview);
    }
    return gdk_pixbuf_scale_simple(preview,
                                   MAX(1, width * size / longest),
                                   MAX(1, height * size / longest),
                                   GDK_INTERP_BILINEAR);
}

static void
on_thumbnail_ready(GObject *source, GAsyncResult *result, gpointer user_data) {
    GTask *task = G_TASK(result);
    g_autoptr(GdkPixbuf) thumbnail = g_task_propagate_pointer(task, NULL);
    if (!thumbnail) {
        return;
    }

    ThumbnailRequest *request = g_task_get_task_data(task);
    g_autoptr(FsearchThumbnailView) self = g_weak_ref_get(&request->view);
    if (!self) {
        return;
    }
    g_autoptr(GtkTreePath) path = gtk_tree_row_reference_get_path(request->row);
    GtkTreeModel *model = gtk_tree_row_reference_get_model(request->row);
    GtkTreeIter iter;
    if (path && gtk_tree_model_get_iter(model, &iter, path)) {
        g_autoptr(GdkPixbuf) scaled = scale_thumbnail(thumbnail, self->size);
        gtk_list_store_set(GTK_LIST_STORE(model), &iter, COLUMN_PREVIEW, thumbnail, COLUMN_PIXBUF, scaled, -1);
    }
}

static gboolean
load_visible_thumbnails(gpointer user_data) {
    FsearchThumbnailView *self = user_data;
    self->thumbnail_source = 0;
    g_autoptr(GtkTreePath) first = NULL;
    g_autoptr(GtkTreePath) last = NULL;
    if (self->rebuilding || !gtk_widget_get_mapped(GTK_WIDGET(self))
        || !gtk_icon_view_get_visible_range(self->icons, &first, &last)) {
        return G_SOURCE_REMOVE;
    }

    GtkTreeModel *model = GTK_TREE_MODEL(self->model);
    GtkTreeIter iter;
    const gint end = gtk_tree_path_get_indices(last)[0];
    for (gint row = gtk_tree_path_get_indices(first)[0]; row <= end; row++) {
        if (!gtk_tree_model_iter_nth_child(model, &iter, NULL, row)) {
            break;
        }

        gboolean pending = FALSE;
        g_autofree char *path = NULL;
        gtk_tree_model_get(model, &iter, COLUMN_PATH, &path, COLUMN_PENDING, &pending, -1);
        if (pending) {
            continue;
        }
        gtk_list_store_set(self->model, &iter, COLUMN_PENDING, TRUE, -1);
        ThumbnailRequest *request = g_new0(ThumbnailRequest, 1);
        request->path = g_steal_pointer(&path);
        g_weak_ref_init(&request->view, self);
        g_autoptr(GtkTreePath) model_path = gtk_tree_model_get_path(model, &iter);
        request->row = gtk_tree_row_reference_new(model, model_path);
        g_autoptr(GTask) task = g_task_new(self->factory, self->page_cancellable, on_thumbnail_ready, NULL);
        g_task_set_task_data(task, request, (GDestroyNotify)thumbnail_request_free);
        g_task_run_in_thread(task, load_thumbnail);
    }
    return G_SOURCE_REMOVE;
}

static void
schedule_thumbnails(FsearchThumbnailView *self) {
    if (!self->thumbnail_source && gtk_widget_get_mapped(GTK_WIDGET(self))) {
        self->thumbnail_source = g_idle_add_full(G_PRIORITY_LOW, load_visible_thumbnails, self, NULL);
    }
}

static void
render_image(GtkCellLayout *layout, GtkCellRenderer *renderer, GtkTreeModel *model, GtkTreeIter *iter, gpointer data) {
    g_autoptr(GdkPixbuf) pixbuf = NULL;
    g_autoptr(GIcon) icon = NULL;
    gtk_tree_model_get(model, iter, COLUMN_PIXBUF, &pixbuf, COLUMN_ICON, &icon, -1);
    if (pixbuf) {
        g_object_set(renderer, "pixbuf", pixbuf, NULL);
    }
    else {
        g_object_set(renderer, "gicon", icon, NULL);
    }
}

static void
append_result(FsearchThumbnailView *self, FsearchDatabaseEntryInfo *info) {
    const char *name = fsearch_database_entry_info_get_name(info)->str;
    const char *path = fsearch_database_entry_info_get_path_full(info)->str;
    const gboolean folder = fsearch_database_entry_info_get_entry_type(info) == DATABASE_ENTRY_TYPE_FOLDER;

    g_autofree char *display_name = g_filename_display_name(name);
    g_autofree char *content_type = folder ? NULL : g_content_type_guess(name, NULL, 0, NULL);
    g_autoptr(GIcon) icon = folder ? g_themed_icon_new("folder")
                                  : g_content_type_get_icon(content_type);
    GtkTreeIter iter;
    gtk_list_store_insert_with_values(self->model,
                                      &iter,
                                      -1,
                                      COLUMN_NAME,
                                      display_name,
                                      COLUMN_PATH,
                                      path,
                                      COLUMN_ICON,
                                      icon,
                                      COLUMN_PENDING,
                                      folder,
                                      -1);
    if (!self->restored_selection && fsearch_database_entry_info_get_selected(info)) {
        g_autoptr(GtkTreePath) item = gtk_tree_model_get_path(GTK_TREE_MODEL(self->model), &iter);
        gtk_icon_view_select_path(self->icons, item);
        self->restored_selection = TRUE;
    }
}

static gboolean
load_page(gpointer user_data) {
    FsearchThumbnailView *self = user_data;
    const guint end = self->start + MIN(PAGE_SIZE, self->count - self->start);
    for (guint index = self->start + self->loaded; index < end; index++) {
        g_autoptr(FsearchDatabaseEntryInfo) info = NULL;
        FsearchResult result = fsearch_database_try_get_item_info(self->db,
                                                                 self->view_id,
                                                                 index,
                                                                 FSEARCH_DATABASE_ENTRY_INFO_FLAG_NAME
                                                                     | FSEARCH_DATABASE_ENTRY_INFO_FLAG_PATH_FULL
                                                                     | FSEARCH_DATABASE_ENTRY_INFO_FLAG_SELECTED,
                                                                 &info);
        if (result == FSEARCH_RESULT_DB_BUSY) {
            return G_SOURCE_CONTINUE;
        }
        if (!info) {
            break;
        }
        append_result(self, info);
        self->loaded++;
    }

    self->load_source = 0;
    self->rebuilding = FALSE;
    schedule_thumbnails(self);
    return G_SOURCE_REMOVE;
}

static void
cancel_page(FsearchThumbnailView *self) {
    g_clear_handle_id(&self->load_source, g_source_remove);
    g_clear_handle_id(&self->thumbnail_source, g_source_remove);
    if (self->page_cancellable) {
        g_cancellable_cancel(self->page_cancellable);
        g_clear_object(&self->page_cancellable);
    }
}

static void
refresh_page(FsearchThumbnailView *self) {
    self->dirty = TRUE;
    if (!gtk_widget_get_mapped(GTK_WIDGET(self))) {
        return;
    }
    self->dirty = FALSE;
    cancel_page(self);
    self->page_cancellable = g_cancellable_new();
    self->rebuilding = TRUE;
    self->restored_selection = FALSE;
    self->loaded = 0;
    gtk_list_store_clear(self->model);
    GtkAdjustment *scroll = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->scroller));
    gtk_adjustment_set_value(scroll, 0);

    gtk_widget_set_visible(self->navigation, self->count > PAGE_SIZE);
    gtk_widget_set_sensitive(self->previous, self->start > 0);
    const guint end = self->start + MIN(PAGE_SIZE, self->count - self->start);
    gtk_widget_set_sensitive(self->next, end < self->count);
    // Translators: First result, last result, and total number of results.
    g_autofree char *position = g_strdup_printf(_("%u–%u of %u"), self->start + 1, end, self->count);
    gtk_label_set_text(GTK_LABEL(self->position), position);

    self->load_source = g_timeout_add(PAGE_LOAD_INTERVAL_MS, load_page, self);
}

static void
on_map(GtkWidget *widget, gpointer user_data) {
    FsearchThumbnailView *self = FSEARCH_THUMBNAIL_VIEW(widget);
    if (self->dirty) {
        refresh_page(self);
    }
    else {
        schedule_thumbnails(self);
    }
}

static void
on_unmap(GtkWidget *widget, gpointer user_data) {
    FsearchThumbnailView *self = FSEARCH_THUMBNAIL_VIEW(widget);
    cancel_page(self);
    self->dirty = TRUE;
}

static void
on_previous_clicked(GtkButton *button, gpointer user_data) {
    FsearchThumbnailView *self = user_data;
    self->start -= PAGE_SIZE;
    refresh_page(self);
}

static void
on_next_clicked(GtkButton *button, gpointer user_data) {
    FsearchThumbnailView *self = user_data;
    self->start += PAGE_SIZE;
    refresh_page(self);
}

static gboolean
on_query_tooltip(GtkWidget *widget, gint x, gint y, gboolean keyboard, GtkTooltip *tooltip, gpointer user_data) {
    FsearchThumbnailView *self = user_data;
    g_autoptr(GtkTreePath) item = NULL;
    if (!gtk_icon_view_get_tooltip_context(self->icons, &x, &y, keyboard, NULL, &item, NULL)) {
        return FALSE;
    }
    g_autofree char *path = fsearch_thumbnail_view_get_path(self, item);
    if (!path) {
        return FALSE;
    }
    g_autofree char *display_path = g_filename_display_name(path);
    gtk_tooltip_set_text(tooltip, display_path);
    gtk_icon_view_set_tooltip_item(self->icons, tooltip, item);
    return TRUE;
}

static void
fsearch_thumbnail_view_dispose(GObject *object) {
    FsearchThumbnailView *self = FSEARCH_THUMBNAIL_VIEW(object);
    cancel_page(self);
    g_clear_object(&self->db);
    g_clear_object(&self->factory);
    g_clear_object(&self->model);
    G_OBJECT_CLASS(fsearch_thumbnail_view_parent_class)->dispose(object);
}

static void
fsearch_thumbnail_view_class_init(FsearchThumbnailViewClass *klass) {
    G_OBJECT_CLASS(klass)->dispose = fsearch_thumbnail_view_dispose;
}

static void
fsearch_thumbnail_view_init(FsearchThumbnailView *self) {
    gtk_orientable_set_orientation(GTK_ORIENTABLE(self), GTK_ORIENTATION_VERTICAL);
    self->dirty = TRUE;
    self->model = gtk_list_store_new(NUM_COLUMNS,
                                     G_TYPE_STRING,
                                     G_TYPE_STRING,
                                     G_TYPE_ICON,
                                     GDK_TYPE_PIXBUF,
                                     GDK_TYPE_PIXBUF,
                                     G_TYPE_BOOLEAN);
#ifdef HAVE_GNOME_DESKTOP_THUMBNAILS
    self->factory = G_OBJECT(gnome_desktop_thumbnail_factory_new(GNOME_DESKTOP_THUMBNAIL_SIZE_LARGE));
#endif
    self->icons = GTK_ICON_VIEW(gtk_icon_view_new_with_model(GTK_TREE_MODEL(self->model)));
    gtk_icon_view_set_selection_mode(self->icons, GTK_SELECTION_SINGLE);
    gtk_icon_view_set_margin(self->icons, 12);
    gtk_icon_view_set_row_spacing(self->icons, 8);
    gtk_icon_view_set_column_spacing(self->icons, 8);
    gtk_widget_set_has_tooltip(GTK_WIDGET(self->icons), TRUE);
    atk_object_set_name(gtk_widget_get_accessible(GTK_WIDGET(self->icons)), _("Thumbnail results"));

    GtkCellLayout *layout = GTK_CELL_LAYOUT(self->icons);
    self->image_renderer = gtk_cell_renderer_pixbuf_new();
    g_object_set(self->image_renderer, "stock-size", GTK_ICON_SIZE_DIALOG, NULL);
    gtk_cell_layout_pack_start(layout, self->image_renderer, FALSE);
    gtk_cell_layout_set_cell_data_func(layout, self->image_renderer, render_image, NULL, NULL);
    self->name_renderer = gtk_cell_renderer_text_new();
    g_object_set(self->name_renderer, "ellipsize", PANGO_ELLIPSIZE_MIDDLE, "alignment", PANGO_ALIGN_CENTER, NULL);
    gtk_cell_layout_pack_start(layout, self->name_renderer, FALSE);
    gtk_cell_layout_add_attribute(layout, self->name_renderer, "text", COLUMN_NAME);

    self->scroller = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(self->scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(self->scroller), GTK_WIDGET(self->icons));
    gtk_box_pack_start(GTK_BOX(self), self->scroller, TRUE, TRUE, 0);

    self->navigation = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_halign(self->navigation, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top(self->navigation, 4);
    gtk_widget_set_margin_bottom(self->navigation, 4);
    self->previous = gtk_button_new_with_label(_("Previous results"));
    self->next = gtk_button_new_with_label(_("Next results"));
    self->position = gtk_label_new(NULL);
    gtk_box_pack_start(GTK_BOX(self->navigation), self->previous, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(self->navigation), self->position, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(self->navigation), self->next, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(self), self->navigation, FALSE, FALSE, 0);
    gtk_widget_show_all(self->navigation);
    gtk_widget_set_no_show_all(self->navigation, TRUE);
    gtk_widget_hide(self->navigation);

    g_signal_connect(self, "map", G_CALLBACK(on_map), NULL);
    g_signal_connect(self, "unmap", G_CALLBACK(on_unmap), NULL);
    g_signal_connect(self->previous, "clicked", G_CALLBACK(on_previous_clicked), self);
    g_signal_connect(self->next, "clicked", G_CALLBACK(on_next_clicked), self);
    g_signal_connect(self->icons, "query-tooltip", G_CALLBACK(on_query_tooltip), self);
    g_signal_connect_swapped(self->icons, "size-allocate", G_CALLBACK(schedule_thumbnails), self);
    GtkAdjustment *scroll = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->scroller));
    g_signal_connect_swapped(scroll, "value-changed", G_CALLBACK(schedule_thumbnails), self);

    fsearch_thumbnail_view_set_size(self, 96);
    gtk_widget_show_all(self->scroller);
}

FsearchThumbnailView *
fsearch_thumbnail_view_new(FsearchDatabase *db) {
    FsearchThumbnailView *self = g_object_new(FSEARCH_TYPE_THUMBNAIL_VIEW, NULL);
    self->db = g_object_ref(db);
    return self;
}

void
fsearch_thumbnail_view_set_results(FsearchThumbnailView *self, guint view_id, guint count, gboolean reset) {
    if (!reset && self->count == count && self->view_id == view_id) {
        return;
    }
    self->view_id = view_id;
    self->count = count;
    if (reset || self->start >= count) {
        self->start = 0;
    }
    refresh_page(self);
}

void
fsearch_thumbnail_view_set_size(FsearchThumbnailView *self, gint size) {
    if (self->size == size) {
        return;
    }
    self->size = size;
    gtk_icon_view_set_item_width(self->icons, size + 12);
    gtk_cell_renderer_set_fixed_size(self->image_renderer, size, size);
    g_object_set(self->name_renderer, "width", size + 12, "xalign", 0.5f, NULL);

    // Reuse decoded previews and let the viewport queue any newly visible items.
    GtkTreeModel *model = GTK_TREE_MODEL(self->model);
    GtkTreeIter iter;
    for (gboolean valid = gtk_tree_model_get_iter_first(model, &iter);
         valid;
         valid = gtk_tree_model_iter_next(model, &iter)) {
        g_autoptr(GdkPixbuf) preview = NULL;
        gtk_tree_model_get(model, &iter, COLUMN_PREVIEW, &preview, -1);
        if (preview) {
            g_autoptr(GdkPixbuf) scaled = scale_thumbnail(preview, size);
            gtk_list_store_set(self->model, &iter, COLUMN_PIXBUF, scaled, -1);
        }
    }
    schedule_thumbnails(self);
}

GtkIconView *
fsearch_thumbnail_view_get_icon_view(FsearchThumbnailView *self) {
    return self->icons;
}

GtkScrolledWindow *
fsearch_thumbnail_view_get_scroller(FsearchThumbnailView *self) {
    return GTK_SCROLLED_WINDOW(self->scroller);
}

char *
fsearch_thumbnail_view_get_path(FsearchThumbnailView *self, GtkTreePath *item) {
    GtkTreeIter iter;
    char *path = NULL;
    GtkTreeModel *model = GTK_TREE_MODEL(self->model);
    if (!self->rebuilding && gtk_tree_model_get_iter(model, &iter, item)) {
        gtk_tree_model_get(model, &iter, COLUMN_PATH, &path, -1);
    }
    return path;
}

gboolean
fsearch_thumbnail_view_get_result_index(FsearchThumbnailView *self, GtkTreePath *item, guint *index) {
    GtkTreeIter iter;
    if (self->rebuilding || !gtk_tree_model_get_iter(GTK_TREE_MODEL(self->model), &iter, item)) {
        return FALSE;
    }
    *index = self->start + gtk_tree_path_get_indices(item)[0];
    return TRUE;
}
