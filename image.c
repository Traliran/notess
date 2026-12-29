// noteSS image attachment implementation. See image.h for the API.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "image.h"

#include <curl/curl.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

#define IMAGE_UPLOAD_TIMEOUT_SEC 10L

struct ImageItem {
    GdkTexture *texture;
    char *path;
    char *filename;
    gboolean temporary;
};

static void image_set_error(char **error, const char *message) {
    if (error != NULL)
        *error = g_strdup(message != NULL ? message : "Unknown image error.");
}

ImageItem *image_item_from_file(const char *path, char **error) {
    if (path == NULL || path[0] == '\0') {
        image_set_error(error, "No image file selected.");
        return NULL;
    }

    GFile *file = g_file_new_for_path(path);
    GError *gerr = NULL;
    GdkTexture *texture = gdk_texture_new_from_file(file, &gerr);
    g_object_unref(file);
    if (texture == NULL) {
        char *msg = g_strdup_printf("Cannot load image: %s",
                                    gerr != NULL ? gerr->message : "invalid image");
        image_set_error(error, msg);
        g_free(msg);
        g_clear_error(&gerr);
        return NULL;
    }

    ImageItem *item = g_new0(ImageItem, 1);
    item->texture = texture;
    item->path = g_strdup(path);
    item->filename = g_path_get_basename(path);
    if (item->filename == NULL || item->filename[0] == '\0') {
        g_free(item->filename);
        item->filename = g_strdup("image.png");
    }
    item->temporary = FALSE;
    return item;
}

ImageItem *image_item_from_texture(GdkTexture *texture, char **error) {
    if (texture == NULL) {
        image_set_error(error, "Clipboard does not contain an image.");
        return NULL;
    }

    GError *gerr = NULL;
    char *tmp_path = NULL;
    int fd = g_file_open_tmp("notess-image-XXXXXX", &tmp_path, &gerr);
    if (fd < 0) {
        char *msg = g_strdup_printf("Cannot create temporary image: %s",
                                    gerr != NULL ? gerr->message : "unknown error");
        image_set_error(error, msg);
        g_free(msg);
        g_clear_error(&gerr);
        return NULL;
    }
    close(fd);

    if (!gdk_texture_save_to_png(texture, tmp_path)) {
        g_unlink(tmp_path);
        g_free(tmp_path);
        image_set_error(error, "Cannot save clipboard image as PNG.");
        return NULL;
    }

    ImageItem *item = g_new0(ImageItem, 1);
    item->texture = g_object_ref(texture);
    item->path = tmp_path;
    item->filename = g_strdup("clipboard.png");
    item->temporary = TRUE;
    return item;
}

GdkTexture *image_item_get_texture(const ImageItem *item) {
    return item != NULL ? item->texture : NULL;
}

const char *image_item_get_path(const ImageItem *item) {
    return item != NULL ? item->path : NULL;
}

const char *image_item_get_filename(const ImageItem *item) {
    return item != NULL ? item->filename : NULL;
}

void image_item_free(ImageItem *item) {
    if (item == NULL)
        return;
    if (item->temporary && item->path != NULL)
        g_unlink(item->path);
    if (item->texture != NULL)
        g_object_unref(item->texture);
    g_free(item->path);
    g_free(item->filename);
    g_free(item);
}

gboolean image_clipboard_has_image(GtkWidget *widget) {
    if (widget == NULL)
        return FALSE;

    GdkClipboard *clipboard = gtk_widget_get_clipboard(widget);
    if (clipboard == NULL)
        return FALSE;

    GdkContentFormats *formats = gdk_clipboard_get_formats(clipboard);
    if (formats == NULL)
        return FALSE;

    if (gdk_content_formats_contain_gtype(formats, GDK_TYPE_TEXTURE))
        return TRUE;

    static const char *const mime_types[] = {
        "image/png", "image/jpeg", "image/webp", "image/gif",
        "image/bmp", "image/tiff", NULL
    };
    for (size_t i = 0; mime_types[i] != NULL; i++) {
        if (gdk_content_formats_contain_mime_type(formats, mime_types[i]))
            return TRUE;
    }
    return FALSE;
}

typedef struct {
    GtkWidget *widget;
    ImageClipboardCallback callback;
    void *data;
} ClipboardRequest;

static void on_clipboard_texture(GObject *source, GAsyncResult *res, gpointer data) {
    ClipboardRequest *req = data;
    GError *gerr = NULL;
    GdkTexture *texture = gdk_clipboard_read_texture_finish(GDK_CLIPBOARD(source), res, &gerr);
    if (texture == NULL) {
        char *msg = g_strdup_printf("Cannot read clipboard image: %s",
                                    gerr != NULL ? gerr->message : "no image");
        req->callback(NULL, msg, req->data);
        g_free(msg);
        g_clear_error(&gerr);
    } else {
        char *err = NULL;
        ImageItem *item = image_item_from_texture(texture, &err);
        g_object_unref(texture);
        req->callback(item, err, req->data);
        g_free(err);
    }
    g_object_unref(req->widget);
    g_free(req);
}

void image_clipboard_read_async(GtkWidget *widget, ImageClipboardCallback cb, void *data) {
    if (widget == NULL || cb == NULL)
        return;

    ClipboardRequest *req = g_new0(ClipboardRequest, 1);
    req->widget = g_object_ref(widget);
    req->callback = cb;
    req->data = data;
    GdkClipboard *clipboard = gtk_widget_get_clipboard(widget);
    gdk_clipboard_read_texture_async(clipboard, NULL, on_clipboard_texture, req);
}

// ---------------------------------------------------------------------------
// Upload to Memos
// ---------------------------------------------------------------------------

typedef struct {
    char *data;
    size_t len;
} ImageResp;

static size_t image_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    ImageResp *resp = userdata;
    size_t n = size * nmemb;
    char *nd = g_realloc(resp->data, resp->len + n + 1);
    if (nd == NULL)
        return 0;
    resp->data = nd;
    memcpy(resp->data + resp->len, ptr, n);
    resp->len += n;
    resp->data[resp->len] = '\0';
    return n;
}

// Extract the string value of the first "name" key from a JSON object.
static char *image_json_extract_name(const char *json) {
    if (json == NULL)
        return NULL;
    const char *p = json;
    while ((p = strstr(p, "\"name\"")) != NULL) {
        const char *q = p + strlen("\"name\"");
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')
            q++;
        if (*q != ':') {
            p += strlen("\"name\"");
            continue;
        }
        q++;
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')
            q++;
        if (*q != '"') {
            p += strlen("\"name\"");
            continue;
        }
        q++;
        GString *out = g_string_new(NULL);
        while (*q != '\0' && *q != '"') {
            if (*q == '\\' && q[1] != '\0') {
                q++;
                switch (*q) {
                case 'n': g_string_append_c(out, '\n'); break;
                case 'r': g_string_append_c(out, '\r'); break;
                case 't': g_string_append_c(out, '\t'); break;
                default: g_string_append_c(out, *q); break;
                }
            } else {
                g_string_append_c(out, *q);
            }
            q++;
        }
        if (*q != '"') {
            g_string_free(out, TRUE);
            return NULL;
        }
        return g_string_free(out, FALSE);
    }
    return NULL;
}

static char *image_alt_filename(const char *filename) {
    const char *name = (filename != NULL && filename[0] != '\0') ? filename : "image.png";
    char *alt = g_path_get_basename(name);
    if (alt == NULL || alt[0] == '\0') {
        g_free(alt);
        alt = g_strdup("image.png");
    }
    for (char *p = alt; *p != '\0'; p++) {
        if (*p == ']' || *p == '[' || *p == '\n' || *p == '\r')
            *p = '_';
    }
    return alt;
}

char *image_upload_file(const char *memos_url, const char *token,
                        const char *local_path, const char *filename, char **error) {
    if (memos_url == NULL || memos_url[0] == '\0' ||
        token == NULL || token[0] == '\0' ||
        local_path == NULL || local_path[0] == '\0') {
        image_set_error(error, "Invalid upload arguments.");
        return NULL;
    }

    char *base = g_strdup(memos_url);
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/') {
        base[blen - 1] = '\0';
        blen--;
    }
    char *endpoint = g_strconcat(base, "/api/v1/attachments", NULL);
    g_free(base);

    CURL *curl = curl_easy_init();
    if (curl == NULL) {
        g_free(endpoint);
        image_set_error(error, "Failed to init libcurl.");
        return NULL;
    }

    char *auth = g_strdup_printf("Authorization: Bearer %s", token);
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, auth);

    curl_mime *mime = curl_mime_init(curl);
    curl_mimepart *part = curl_mime_addpart(mime);
    CURLcode mrc = curl_mime_name(part, "file");
    if (mrc == CURLE_OK)
        mrc = curl_mime_filedata(part, local_path);
    if (mrc == CURLE_OK)
        mrc = curl_mime_filename(part, (filename != NULL && filename[0] != '\0')
                                          ? filename : "image.png");
    if (mrc != CURLE_OK) {
        char *msg = g_strdup_printf("Cannot attach image file: %s",
                                    curl_easy_strerror(mrc));
        image_set_error(error, msg);
        g_free(msg);
        curl_mime_free(mime);
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        g_free(auth);
        g_free(endpoint);
        return NULL;
    }

    ImageResp resp = {0};
    char errbuf[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(curl, CURLOPT_URL, endpoint);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, image_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, IMAGE_UPLOAD_TIMEOUT_SEC);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "noteSS/1.1.0");

    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    if (rc == CURLE_OK)
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);

    char *result = NULL;
    if (rc != CURLE_OK) {
        char *msg = g_strdup_printf("%s", errbuf[0] != '\0' ? errbuf : curl_easy_strerror(rc));
        image_set_error(error, msg);
        g_free(msg);
    } else if (code != 200 && code != 201) {
        char *msg = g_strdup_printf("Attachment upload returned HTTP %ld.", code);
        image_set_error(error, msg);
        g_free(msg);
    } else {
        char *name = image_json_extract_name(resp.data);
        if (name == NULL || name[0] == '\0') {
            image_set_error(error, "Attachment response has no name.");
            g_free(name);
        } else {
            char *url = NULL;
            if (g_str_has_prefix(name, "attachments/"))
                url = g_strdup_printf("/file/%s", name);
            else if (name[0] == '/')
                url = g_strdup_printf("/file%s", name);
            else
                url = g_strdup_printf("/file/attachments/%s", name);

            char *alt = image_alt_filename(filename != NULL ? filename : local_path);
            result = g_strdup_printf("![%s](%s)", alt, url);
            g_free(alt);
            g_free(url);
            g_free(name);
        }
    }

    g_free(resp.data);
    curl_mime_free(mime);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    g_free(auth);
    g_free(endpoint);
    return result;
}

char *image_upload_all(const char *memos_url, const char *token,
                       const char *const *paths, const char *const *filenames,
                       size_t count, char **error) {
    if (count == 0)
        return g_strdup("");

    GString *out = g_string_new(NULL);
    for (size_t i = 0; i < count; i++) {
        const char *path = paths != NULL ? paths[i] : NULL;
        const char *name = filenames != NULL ? filenames[i] : NULL;
        char *err = NULL;
        char *link = image_upload_file(memos_url, token, path, name, &err);
        if (link == NULL) {
            image_set_error(error, err != NULL ? err : "Image upload failed.");
            g_free(err);
            g_string_free(out, TRUE);
            return NULL;
        }
        if (i > 0)
            g_string_append_c(out, '\n');
        g_string_append(out, link);
        g_free(link);
    }
    return g_string_free(out, FALSE);
}
