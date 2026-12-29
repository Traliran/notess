// noteSS image attachment loading and upload module.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef NOTESS_IMAGE_H
#define NOTESS_IMAGE_H

#include <gtk/gtk.h>
#include <stddef.h>

typedef struct ImageItem ImageItem;

// Load an image from a file. Returns NULL and sets *error on failure.
ImageItem *image_item_from_file(const char *path, char **error);

// Create an image item from a clipboard texture (saved to a temporary PNG).
// Returns NULL and sets *error on failure.
ImageItem *image_item_from_texture(GdkTexture *texture, char **error);

GdkTexture *image_item_get_texture(const ImageItem *item);
const char *image_item_get_path(const ImageItem *item);
const char *image_item_get_filename(const ImageItem *item);
void image_item_free(ImageItem *item);

// TRUE when the widget's clipboard offers an image.
gboolean image_clipboard_has_image(GtkWidget *widget);

// Asynchronously read an image from the widget's clipboard and invoke cb on
// the main thread. cb receives either an item or an error message.
typedef void (*ImageClipboardCallback)(ImageItem *item, const char *error, void *data);
void image_clipboard_read_async(GtkWidget *widget, ImageClipboardCallback cb, void *data);

// Upload one local file to Memos as an attachment and return its markdown
// link. Returns NULL and sets *error on failure. Caller frees with g_free().
char *image_upload_file(const char *memos_url, const char *token,
                        const char *local_path, const char *filename, char **error);

// Upload all files and join their markdown links with newlines.
// Returns an empty string for count == 0, NULL and *error on failure.
char *image_upload_all(const char *memos_url, const char *token,
                       const char *const *paths, const char *const *filenames,
                       size_t count, char **error);

#endif // NOTESS_IMAGE_H
