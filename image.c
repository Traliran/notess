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

// Extract a string field from a flat JSON object (e.g. "name", "filename").
static char *image_json_extract_string(const char *json, const char *key) {
    if (json == NULL || key == NULL)
        return NULL;
    char *needle = g_strdup_printf("\"%s\"", key);
    size_t nlen = strlen(needle);
    const char *p = json;
    char *result = NULL;

    while ((p = strstr(p, needle)) != NULL) {
        const char *q = p + nlen;
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')
            q++;
        if (*q != ':') {
            p += nlen;
            continue;
        }
        q++;
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')
            q++;
        if (*q != '"') {
            p += nlen;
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
        if (*q == '"')
            result = g_string_free(out, FALSE);
        else
            g_string_free(out, TRUE);
        break;
    }

    g_free(needle);
    return result;
}

static const char *image_mime_type(const char *filename) {
    static const struct {
        const char *ext;
        const char *mime;
    } types[] = {
        {".png", "image/png"},   {".jpg", "image/jpeg"},
        {".jpeg", "image/jpeg"}, {".webp", "image/webp"},
        {".gif", "image/gif"},   {".bmp", "image/bmp"},
        {".tif", "image/tiff"},  {".tiff", "image/tiff"},
    };
    const char *dot = filename != NULL ? strrchr(filename, '.') : NULL;
    if (dot != NULL) {
        for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
            if (g_ascii_strcasecmp(dot, types[i].ext) == 0)
                return types[i].mime;
        }
    }
    return "application/octet-stream";
}

static void image_json_append_escaped(GString *out, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        switch (*p) {
        case '"': g_string_append(out, "\\\""); break;
        case '\\': g_string_append(out, "\\\\"); break;
        case '\n': g_string_append(out, "\\n"); break;
        case '\r': g_string_append(out, "\\r"); break;
        case '\t': g_string_append(out, "\\t"); break;
        default:
            if (*p < 0x20)
                g_string_append_printf(out, "\\u%04x", *p);
            else
                g_string_append_c(out, (char)*p);
            break;
        }
    }
}

static char *image_build_upload_json(const char *local_path, const char *filename,
                                     char **error) {
    GError *gerr = NULL;
    char *content = NULL;
    gsize len = 0;
    if (!g_file_get_contents(local_path, &content, &len, &gerr)) {
        char *msg = g_strdup_printf("Cannot read image file: %s",
                                    gerr != NULL ? gerr->message : "unknown error");
        image_set_error(error, msg);
        g_free(msg);
        g_clear_error(&gerr);
        return NULL;
    }

    char *b64 = g_base64_encode((const guchar *)content, len);
    g_free(content);
    if (b64 == NULL) {
        image_set_error(error, "Out of memory while encoding image.");
        return NULL;
    }

    GString *json = g_string_new("{\"filename\":\"");
    image_json_append_escaped(json, filename);
    g_string_append(json, "\",\"type\":\"");
    image_json_append_escaped(json, image_mime_type(filename));
    g_string_append(json, "\",\"content\":\"");
    g_string_append(json, b64);
    g_string_append(json, "\"}");
    g_free(b64);
    return g_string_free(json, FALSE);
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

static char *image_markdown_link(const char *name, const char *server_filename,
                                 const char *fallback_filename) {
    GString *url = g_string_new("/file/");
    if (name[0] == '/') {
        g_string_assign(url, "/file");
        g_string_append(url, name);
    } else if (g_str_has_prefix(name, "attachments/")) {
        g_string_append(url, name);
    } else {
        g_string_append(url, "attachments/");
        g_string_append(url, name);
    }
    if (server_filename != NULL && server_filename[0] != '\0') {
        char *escaped = g_uri_escape_string(server_filename, NULL, FALSE);
        g_string_append_c(url, '/');
        g_string_append(url, escaped != NULL ? escaped : server_filename);
        g_free(escaped);
    }

    char *alt = image_alt_filename(fallback_filename);
    char *result = g_strdup_printf("![%s](%s)", alt, url->str);
    g_free(alt);
    g_string_free(url, TRUE);
    return result;
}

static char *image_response_to_link(const char *json, const char *fallback_filename,
                                    char **error) {
    char *name = image_json_extract_string(json, "name");
    char *server_filename = image_json_extract_string(json, "filename");
    char *link = NULL;
    if (name == NULL || name[0] == '\0') {
        image_set_error(error, "Attachment response has no name.");
    } else {
        link = image_markdown_link(name, server_filename, fallback_filename);
    }
    g_free(name);
    g_free(server_filename);
    return link;
}

static char *image_http_status_message(long code, const char *body) {
    if (body != NULL) {
        while (*body == ' ' || *body == '\t' || *body == '\n' || *body == '\r')
            body++;
        if (*body != '\0') {
            char *snippet = g_strndup(body, 300);
            char *msg = g_strdup_printf("Attachment upload returned HTTP %ld: %s",
                                        code, snippet);
            g_free(snippet);
            return msg;
        }
    }
    return g_strdup_printf("Attachment upload returned HTTP %ld.", code);
}

static CURLcode image_post_json(const char *endpoint, const char *token,
                                const char *json_body, ImageResp *resp,
                                long *code_out, char *errbuf) {
    *code_out = 0;
    CURL *curl = curl_easy_init();
    if (curl == NULL)
        return CURLE_FAILED_INIT;

    char *auth = g_strdup_printf("Authorization: Bearer %s", token);
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Expect:");
    headers = curl_slist_append(headers, auth);

    curl_easy_setopt(curl, CURLOPT_URL, endpoint);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, image_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, resp);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, IMAGE_UPLOAD_TIMEOUT_SEC);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "noteSS/1.1.0");

    CURLcode rc = curl_easy_perform(curl);
    if (rc == CURLE_OK)
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, code_out);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    g_free(auth);
    return rc;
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

    const char *send_name = (filename != NULL && filename[0] != '\0')
                                ? filename
                                : "image.png";
    char *json_body = image_build_upload_json(local_path, send_name, error);
    if (json_body == NULL) {
        g_free(endpoint);
        return NULL;
    }

    ImageResp resp = {0};
    char errbuf[CURL_ERROR_SIZE] = {0};
    long code = 0;
    CURLcode rc = image_post_json(endpoint, token, json_body, &resp, &code, errbuf);
    g_free(json_body);

    char *result = NULL;
    if (rc != CURLE_OK) {
        char *msg = g_strdup(errbuf[0] != '\0' ? errbuf : curl_easy_strerror(rc));
        image_set_error(error, msg);
        g_free(msg);
    } else if (code != 200 && code != 201) {
        char *msg = image_http_status_message(code, resp.data);
        image_set_error(error, msg);
        g_free(msg);
    } else {
        result = image_response_to_link(resp.data,
                                        filename != NULL ? filename : local_path,
                                        error);
    }

    g_free(resp.data);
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
