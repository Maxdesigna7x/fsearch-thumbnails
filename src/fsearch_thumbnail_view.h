/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#pragma once

#include <gtk/gtk.h>

#include "fsearch_database.h"

G_BEGIN_DECLS

#define FSEARCH_MAX_THUMBNAIL_SIZE 256

#define FSEARCH_TYPE_THUMBNAIL_VIEW (fsearch_thumbnail_view_get_type())
G_DECLARE_FINAL_TYPE(FsearchThumbnailView, fsearch_thumbnail_view, FSEARCH, THUMBNAIL_VIEW, GtkBox)

FsearchThumbnailView *
fsearch_thumbnail_view_new(FsearchDatabase *db);

void
fsearch_thumbnail_view_set_results(FsearchThumbnailView *self, guint view_id, guint count, gboolean reset);

void
fsearch_thumbnail_view_set_size(FsearchThumbnailView *self, gint size);

GtkIconView *
fsearch_thumbnail_view_get_icon_view(FsearchThumbnailView *self);

GtkScrolledWindow *
fsearch_thumbnail_view_get_scroller(FsearchThumbnailView *self);

char *
fsearch_thumbnail_view_get_path(FsearchThumbnailView *self, GtkTreePath *item);

gboolean
fsearch_thumbnail_view_get_result_index(FsearchThumbnailView *self, GtkTreePath *item, guint *index);

G_END_DECLS
