// noteSS dependency-free tests (GLib + POSIX mock HTTP server).
//
// SPDX-License-Identifier: GPL-3.0-or-later

#define main notess_program_main
#include "../main.c"
#undef main

#include <arpa/inet.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static gboolean have_gtk = FALSE;

// ---------------------------------------------------------------------------
// Generic helpers
// ---------------------------------------------------------------------------

#define WAIT_FOR(cond, timeout_ms)                                                   \
    do {                                                                            \
        gint64 _deadline = g_get_monotonic_time() + (gint64)(timeout_ms) * 1000;     \
        while (!(cond)) {                                                           \
            while (g_main_context_iteration(NULL, FALSE)) {                         \
            }                                                                       \
            if (g_get_monotonic_time() > _deadline)                                 \
                break;                                                              \
            g_usleep(5000);                                                         \
        }                                                                           \
        while (g_main_context_iteration(NULL, FALSE)) {                             \
        }                                                                           \
    } while (0)

static void test_pump(void) {
    while (g_main_context_iteration(NULL, FALSE)) {
    }
}

static char *test_temp_dir(const char *prefix) {
    GError *err = NULL;
    char *tmpl = g_strdup_printf("%sXXXXXX", prefix);
    char *dir = g_dir_make_tmp(tmpl, &err);
    g_free(tmpl);
    g_assert_no_error(err);
    g_assert_nonnull(dir);
    return dir;
}

static void test_rm_rf(const char *path) {
    GStatBuf st;
    if (g_stat(path, &st) != 0)
        return;
    if (S_ISDIR(st.st_mode)) {
        GDir *dir = g_dir_open(path, 0, NULL);
        if (dir != NULL) {
            const char *name;
            while ((name = g_dir_read_name(dir)) != NULL) {
                char *child = g_build_filename(path, name, NULL);
                test_rm_rf(child);
                g_free(child);
            }
            g_dir_close(dir);
        }
        g_rmdir(path);
    } else {
        g_unlink(path);
    }
}

static gboolean test_mem_contains(const char *hay, size_t len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0)
        return TRUE;
    if (len < nlen)
        return FALSE;
    for (size_t i = 0; i + nlen <= len; i++) {
        if (memcmp(hay + i, needle, nlen) == 0)
            return TRUE;
    }
    return FALSE;
}

static void test_destroy_windows(GtkWindow *keep1, GtkWindow *keep2) {
    if (!have_gtk)
        return;
    GListModel *tops = gtk_window_get_toplevels();
    guint n = g_list_model_get_n_items(tops);
    GPtrArray *windows = g_ptr_array_new_with_free_func(g_object_unref);
    for (guint i = 0; i < n; i++) {
        gpointer item = g_list_model_get_item(tops, i);
        if (item != NULL)
            g_ptr_array_add(windows, item);
    }
    for (guint i = 0; i < windows->len; i++) {
        gpointer item = g_ptr_array_index(windows, i);
        if (GTK_IS_WINDOW(item)) {
            GtkWindow *w = GTK_WINDOW(item);
            if (w != keep1 && w != keep2)
                gtk_window_destroy(w);
        }
    }
    g_ptr_array_free(windows, TRUE);
    test_pump();
}

static void test_destroy_all_windows(void) {
    test_destroy_windows(NULL, NULL);
}

static void test_destroy_other_windows(GtkWindow *keep1, GtkWindow *keep2) {
    test_destroy_windows(keep1, keep2);
}

static const char TEST_PNG_B64[] =
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=";

static char *test_write_png(const char *dir, const char *name) {
    gsize len = 0;
    guchar *data = g_base64_decode(TEST_PNG_B64, &len);
    g_assert_nonnull(data);
    g_assert_cmpuint(len, >, 0);
    char *path = g_build_filename(dir, name, NULL);
    GError *err = NULL;
    g_assert_true(g_file_set_contents(path, (const char *)data, (gssize)len, &err));
    g_assert_no_error(err);
    g_free(data);
    return path;
}

static gboolean test_dir_is_empty(const char *dir) {
    GDir *d = g_dir_open(dir, 0, NULL);
    if (d == NULL)
        return TRUE;
    gboolean empty = g_dir_read_name(d) == NULL;
    g_dir_close(d);
    return empty;
}

static guint test_box_children(GtkWidget *box) {
    guint n = 0;
    for (GtkWidget *c = gtk_widget_get_first_child(box); c != NULL;
         c = gtk_widget_get_next_sibling(c))
        n++;
    return n;
}

// ---------------------------------------------------------------------------
// Mock HTTP server
// ---------------------------------------------------------------------------

typedef struct {
    char *method;
    char *path;
    char *headers;
    char *body;
    size_t body_len;
} MockRequest;

typedef struct {
    int listen_fd;
    int port;
    pthread_t tid;
    volatile gboolean stop;
    pthread_mutex_t lock;
    GPtrArray *requests;
    int attachment_status;
    char *attachment_body;
    int memo_status;
    char *memo_body;
} MockServer;

static void mock_request_free(gpointer data) {
    MockRequest *r = data;
    g_free(r->method);
    g_free(r->path);
    g_free(r->headers);
    g_free(r->body);
    g_free(r);
}

static gboolean mock_read_more(int fd, char **buf, size_t *len, size_t *cap) {
    char tmp[4096];
    ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
    if (n <= 0)
        return FALSE;
    if (*len + (size_t)n + 1 > *cap) {
        *cap = (*cap == 0 ? 4096 : *cap * 2) + (size_t)n;
        *buf = g_realloc(*buf, *cap);
    }
    memcpy(*buf + *len, tmp, (size_t)n);
    *len += (size_t)n;
    (*buf)[*len] = '\0';
    return TRUE;
}

static gboolean mock_strcasestr(const char *hay, const char *needle) {
    char *h = g_ascii_strdown(hay, -1);
    char *n = g_ascii_strdown(needle, -1);
    gboolean found = strstr(h, n) != NULL;
    g_free(h);
    g_free(n);
    return found;
}

static void mock_send_all(int fd, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0)
            break;
        sent += (size_t)n;
    }
}

static void mock_handle_conn(MockServer *s, int fd) {
    char *buf = NULL;
    size_t len = 0;
    size_t cap = 0;
    char *hdr_end = NULL;

    while (TRUE) {
        if (buf != NULL)
            hdr_end = strstr(buf, "\r\n\r\n");
        if (hdr_end != NULL)
            break;
        if (!mock_read_more(fd, &buf, &len, &cap))
            goto done;
    }

    size_t header_len = (size_t)(hdr_end - buf) + 4;
    char *line_end = strstr(buf, "\r\n");
    if (line_end == NULL)
        goto done;

    char *req_line = g_strndup(buf, (size_t)(line_end - buf));
    char *sp1 = strchr(req_line, ' ');
    if (sp1 == NULL) {
        g_free(req_line);
        goto done;
    }
    *sp1 = '\0';
    char *path_start = sp1 + 1;
    char *sp2 = strchr(path_start, ' ');
    if (sp2 != NULL)
        *sp2 = '\0';

    char *method = g_strdup(req_line);
    char *path = g_strdup(path_start);
    g_free(req_line);

    long content_length = -1;
    gboolean chunked = FALSE;
    char *headers_block = g_strndup(buf, header_len);
    char *h = strstr(headers_block, "\r\n");
    if (h != NULL)
        h += 2;
    while (h != NULL && *h != '\0') {
        char *e = strstr(h, "\r\n");
        if (e == NULL)
            break;
        char *line = g_strndup(h, (size_t)(e - h));
        if (g_ascii_strncasecmp(line, "Content-Length:", 15) == 0)
            content_length = strtol(line + 15, NULL, 10);
        if (g_ascii_strncasecmp(line, "Transfer-Encoding:", 18) == 0 &&
            mock_strcasestr(line, "chunked"))
            chunked = TRUE;
        g_free(line);
        h = e + 2;
        if (*h == '\0')
            break;
    }

    char *body = NULL;
    size_t body_len = 0;
    if (content_length >= 0) {
        size_t want = header_len + (size_t)content_length;
        while (len < want) {
            if (!mock_read_more(fd, &buf, &len, &cap))
                break;
        }
        size_t avail = len > header_len ? len - header_len : 0;
        body_len = avail < (size_t)content_length ? avail : (size_t)content_length;
        body = g_malloc(body_len + 1);
        memcpy(body, buf + header_len, body_len);
        body[body_len] = '\0';
    } else if (chunked) {
        GString *bg = g_string_new(NULL);
        size_t pos = header_len;
        while (TRUE) {
            char *crlf = buf != NULL ? strstr(buf + pos, "\r\n") : NULL;
            while (crlf == NULL) {
                if (!mock_read_more(fd, &buf, &len, &cap))
                    break;
                crlf = strstr(buf + pos, "\r\n");
            }
            if (crlf == NULL)
                break;
            char *hex = g_strndup(buf + pos, (size_t)(crlf - (buf + pos)));
            unsigned long chunk = strtoul(hex, NULL, 16);
            g_free(hex);
            pos = (size_t)(crlf - buf) + 2;
            if (chunk == 0)
                break;
            while (len < pos + chunk + 2) {
                if (!mock_read_more(fd, &buf, &len, &cap))
                    break;
            }
            size_t avail = len > pos ? len - pos : 0;
            size_t take = avail < chunk ? avail : (size_t)chunk;
            g_string_append_len(bg, buf + pos, (gssize)take);
            pos += take;
            if (take == chunk && len >= pos + 2 && strncmp(buf + pos, "\r\n", 2) == 0)
                pos += 2;
        }
        body_len = bg->len;
        body = g_string_free(bg, FALSE);
    } else {
        body = g_strdup("");
        body_len = 0;
    }

    MockRequest *req = g_new0(MockRequest, 1);
    req->method = method;
    req->path = path;
    req->headers = headers_block;
    req->body = body;
    req->body_len = body_len;

    pthread_mutex_lock(&s->lock);
    g_ptr_array_add(s->requests, req);
    int status;
    const char *rbody;
    if (strstr(path, "/api/v1/attachments") != NULL) {
        status = s->attachment_status;
        rbody = s->attachment_body;
    } else if (strstr(path, "/api/v1/memos") != NULL) {
        status = s->memo_status;
        rbody = s->memo_body;
    } else {
        status = 404;
        rbody = "{}";
    }
    char *resp = g_strdup_printf(
        "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
        status, status == 200 ? "OK" : (status == 201 ? "Created" : "Error"),
        strlen(rbody), rbody);
    pthread_mutex_unlock(&s->lock);

    mock_send_all(fd, resp, strlen(resp));
    g_free(resp);

done:
    g_free(buf);
}

static void *mock_thread_func(void *arg) {
    MockServer *s = arg;
    while (!s->stop) {
        struct pollfd pfd = {.fd = s->listen_fd, .events = POLLIN, .revents = 0};
        int pr = poll(&pfd, 1, 50);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            int cfd = accept(s->listen_fd, NULL, NULL);
            if (cfd >= 0) {
                mock_handle_conn(s, cfd);
                close(cfd);
            }
        }
    }
    return NULL;
}

static MockServer *mock_server_start(void) {
    MockServer *s = g_new0(MockServer, 1);
    s->requests = g_ptr_array_new_with_free_func(mock_request_free);
    pthread_mutex_init(&s->lock, NULL);
    s->attachment_status = 200;
    s->attachment_body = g_strdup("{\"name\":\"attachments/fake\",\"filename\":\"fake.png\"}");
    s->memo_status = 201;
    s->memo_body = g_strdup("{}");
    s->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    g_assert_cmpint(s->listen_fd, >=, 0);
    int one = 1;
    setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    g_assert_cmpint(bind(s->listen_fd, (struct sockaddr *)&addr, sizeof(addr)), ==, 0);
    socklen_t alen = sizeof(addr);
    g_assert_cmpint(getsockname(s->listen_fd, (struct sockaddr *)&addr, &alen), ==, 0);
    s->port = ntohs(addr.sin_port);
    g_assert_cmpint(listen(s->listen_fd, 16), ==, 0);
    g_assert_cmpint(pthread_create(&s->tid, NULL, mock_thread_func, s), ==, 0);
    return s;
}

static void mock_server_stop(MockServer *s) {
    if (s == NULL)
        return;
    s->stop = TRUE;
    pthread_join(s->tid, NULL);
    close(s->listen_fd);
    g_ptr_array_free(s->requests, TRUE);
    g_free(s->attachment_body);
    g_free(s->memo_body);
    pthread_mutex_destroy(&s->lock);
    g_free(s);
}

static char *mock_url(const MockServer *s) {
    return g_strdup_printf("http://127.0.0.1:%d", s->port);
}

static guint mock_request_count(MockServer *s, const char *path_part) {
    pthread_mutex_lock(&s->lock);
    guint n = 0;
    for (guint i = 0; i < s->requests->len; i++) {
        MockRequest *r = g_ptr_array_index(s->requests, i);
        if (path_part == NULL || strstr(r->path, path_part) != NULL)
            n++;
    }
    pthread_mutex_unlock(&s->lock);
    return n;
}

static MockRequest *mock_request_at(MockServer *s, guint idx) {
    pthread_mutex_lock(&s->lock);
    MockRequest *r = idx < s->requests->len ? g_ptr_array_index(s->requests, idx) : NULL;
    pthread_mutex_unlock(&s->lock);
    return r;
}

static void mock_reset_requests(MockServer *s) {
    pthread_mutex_lock(&s->lock);
    g_ptr_array_set_size(s->requests, 0);
    pthread_mutex_unlock(&s->lock);
}

static void mock_set_response(MockServer *s, gboolean attachment, int status,
                              const char *body) {
    pthread_mutex_lock(&s->lock);
    if (attachment) {
        s->attachment_status = status;
        g_free(s->attachment_body);
        s->attachment_body = g_strdup(body);
    } else {
        s->memo_status = status;
        g_free(s->memo_body);
        s->memo_body = g_strdup(body);
    }
    pthread_mutex_unlock(&s->lock);
}

// ---------------------------------------------------------------------------
// Tests: config, helpers, JSON
// ---------------------------------------------------------------------------

static void test_helpers_and_config(void) {
    char t1[] = "  hello \t\r\n";
    g_assert_cmpstr(trim(t1), ==, "hello");
    char t2[] = "   ";
    g_assert_cmpstr(trim(t2), ==, "");

    char u1[] = "https://memos.example.com///";
    strip_trailing_slash(u1);
    g_assert_cmpstr(u1, ==, "https://memos.example.com");
    char u2[] = "///";
    strip_trailing_slash(u2);
    g_assert_cmpstr(u2, ==, "");

    char *esc = json_escape("a\"b\\c\n\r\t\b\f\x01");
    g_assert_nonnull(esc);
    g_assert_cmpstr(esc, ==, "a\\\"b\\\\c\\n\\r\\t\\b\\f\\u0001");
    g_free(esc);

    char *body = json_build_memo("a\"b\nc");
    g_assert_nonnull(body);
    g_assert_cmpstr(body, ==, "{\"content\": \"a\\\"b\\nc\"}");
    g_free(body);

    char *root = test_temp_dir("notess-config-");
    char *cfgdir = g_build_filename(root, "cfg", NULL);
    g_setenv("XDG_CONFIG_HOME", cfgdir, TRUE);
    char *path = config_file_path();
    g_assert_nonnull(path);
    char *expected = g_build_filename(cfgdir, "noteSS", "config.conf", NULL);
    g_assert_cmpstr(path, ==, expected);
    g_free(expected);

    AppConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    g_assert_false(config_load(path, &cfg));

    AppConfig save;
    memset(&save, 0, sizeof(save));
    snprintf(save.memos_url, sizeof(save.memos_url), "https://example.com/");
    snprintf(save.access_token, sizeof(save.access_token), "secret-token");
    g_assert_true(config_save(path, &save));

    GStatBuf st;
    g_assert_cmpint(g_stat(path, &st), ==, 0);
    g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
    char *parent = g_path_get_dirname(path);
    g_assert_cmpint(g_stat(parent, &st), ==, 0);
    g_assert_cmpuint(st.st_mode & 0777, ==, 0700);
    g_free(parent);

    AppConfig loaded;
    g_assert_true(config_load(path, &loaded));
    g_assert_cmpstr(loaded.memos_url, ==, "https://example.com");
    g_assert_cmpstr(loaded.access_token, ==, "secret-token");

    // Partial config and comments/unknown lines.
    GError *err = NULL;
    g_assert_true(g_file_set_contents(path,
                                      "# comment\n\n; other\n"
                                      "memos_url = https://x.example/ \n"
                                      "unknown=value\n",
                                      -1, &err));
    g_assert_no_error(err);
    g_assert_false(config_load(path, &loaded));
    g_assert_cmpstr(loaded.memos_url, ==, "https://x.example");

    g_free(path);
    g_free(cfgdir);
    test_rm_rf(root);
    g_free(root);
}

// ---------------------------------------------------------------------------
// Tests: image module
// ---------------------------------------------------------------------------

typedef struct {
    gboolean done;
    ImageItem *item;
    char *error;
} ClipRead;

static void clip_read_cb(ImageItem *it, const char *error, void *data) {
    ClipRead *c = data;
    c->done = TRUE;
    c->item = it;
    c->error = g_strdup(error);
}

static void test_image_item_and_clipboard(void) {
    if (!have_gtk) {
        g_test_skip("No GTK display available");
        return;
    }

    char *dir = test_temp_dir("notess-image-item-");
    char *png = test_write_png(dir, "one.png");

    char *err = NULL;
    g_assert_null(image_item_from_file(NULL, &err));
    g_assert_nonnull(err);
    g_free(err);
    err = NULL;

    g_assert_null(image_item_from_file("/nonexistent/nope.png", &err));
    g_assert_nonnull(err);
    g_free(err);
    err = NULL;

    ImageItem *item = image_item_from_file(png, &err);
    g_assert_null(err);
    g_assert_nonnull(item);
    g_assert_cmpstr(image_item_get_path(item), ==, png);
    g_assert_cmpstr(image_item_get_filename(item), ==, "one.png");
    GdkTexture *tex = image_item_get_texture(item);
    g_assert_nonnull(tex);
    g_assert_cmpint(gdk_texture_get_width(tex), ==, 1);
    g_assert_cmpint(gdk_texture_get_height(tex), ==, 1);
    g_object_ref(tex);
    image_item_free(item);
    g_assert_true(g_file_test(png, G_FILE_TEST_EXISTS));

    g_assert_null(image_item_from_texture(NULL, &err));
    g_assert_nonnull(err);
    g_free(err);
    err = NULL;

    item = image_item_from_texture(tex, &err);
    g_assert_null(err);
    g_assert_nonnull(item);
    g_assert_cmpstr(image_item_get_filename(item), ==, "clipboard.png");
    char *tmp_path = g_strdup(image_item_get_path(item));
    g_assert_true(g_file_test(tmp_path, G_FILE_TEST_EXISTS));
    image_item_free(item);
    g_assert_false(g_file_test(tmp_path, G_FILE_TEST_EXISTS));
    g_free(tmp_path);

    // Clipboard detection and async read.
    GtkWidget *win = gtk_window_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_window_set_child(GTK_WINDOW(win), box);
    gtk_window_present(GTK_WINDOW(win));
    test_pump();

    GdkClipboard *clip = gtk_widget_get_clipboard(box);
    g_assert_nonnull(clip);
    gdk_clipboard_set_text(clip, "plain text");
    g_assert_false(image_clipboard_has_image(box));

    gdk_clipboard_set_texture(clip, tex);
    g_assert_true(image_clipboard_has_image(box));

    ClipRead cr = {0};
    image_clipboard_read_async(box, clip_read_cb, &cr);
    WAIT_FOR(cr.done, 3000);
    g_assert_true(cr.done);
    g_assert_null(cr.error);
    g_assert_nonnull(cr.item);
    image_item_free(cr.item);
    g_free(cr.error);

    g_object_unref(tex);
    gtk_window_destroy(GTK_WINDOW(win));
    g_free(png);
    test_rm_rf(dir);
    g_free(dir);
}

static void test_image_upload(void) {
    MockServer *srv = mock_server_start();
    char *url = mock_url(srv);
    char *dir = test_temp_dir("notess-upload-");
    char *png = test_write_png(dir, "photo.png");

    char *err = NULL;
    char *link = image_upload_file(url, "secret", png, "photo.png", &err);
    g_assert_null(err);
    g_assert_nonnull(link);
    g_assert_cmpstr(link, ==, "![photo.png](/file/attachments/fake/fake.png)");
    g_free(link);
    g_assert_cmpuint(mock_request_count(srv, "/api/v1/attachments"), ==, 1);
    MockRequest *r = mock_request_at(srv, 0);
    g_assert_cmpstr(r->method, ==, "POST");
    g_assert_cmpstr(r->path, ==, "/api/v1/attachments");
    g_assert_nonnull(strstr(r->headers, "Authorization: Bearer secret"));
    g_assert_true(mock_strcasestr(r->headers, "content-type: application/json"));
    g_assert_true(test_mem_contains(r->body, r->body_len, "\"filename\":\"photo.png\""));
    g_assert_true(test_mem_contains(r->body, r->body_len, "\"type\":\"image/png\""));
    g_assert_true(test_mem_contains(r->body, r->body_len,
                                    "\"content\":\"iVBORw0KGgo"));

    mock_set_response(srv, TRUE, 201,
                      "{ \"name\" : \"attachments/abc\", \"filename\" : \"photo.png\" }");
    link = image_upload_file(url, "secret", png, "photo.png", &err);
    g_assert_null(err);
    g_assert_cmpstr(link, ==, "![photo.png](/file/attachments/abc/photo.png)");
    g_free(link);

    mock_set_response(srv, TRUE, 200,
                      "{\"name\":\"/attachments/x\",\"filename\":\"photo.png\"}");
    link = image_upload_file(url, "secret", png, "photo.png", &err);
    g_assert_null(err);
    g_assert_cmpstr(link, ==, "![photo.png](/file/attachments/x/photo.png)");
    g_free(link);

    mock_reset_requests(srv);
    const char *paths[] = {png, png};
    const char *names[] = {"a.png", "b.png"};
    link = image_upload_all(url, "secret", paths, names, 2, &err);
    g_assert_null(err);
    g_assert_nonnull(link);
    g_assert_cmpstr(link, ==,
                    "![a.png](/file/attachments/x/photo.png)\n![b.png](/file/attachments/x/photo.png)");
    g_free(link);
    g_assert_cmpuint(mock_request_count(srv, "/api/v1/attachments"), ==, 2);

    link = image_upload_all(url, "secret", NULL, NULL, 0, &err);
    g_assert_null(err);
    g_assert_cmpstr(link, ==, "");
    g_free(link);

    mock_set_response(srv, TRUE, 500, "upstream error");
    g_assert_null(image_upload_file(url, "secret", png, "photo.png", &err));
    g_assert_nonnull(err);
    g_assert_nonnull(strstr(err, "500"));
    g_assert_nonnull(strstr(err, "upstream error"));
    g_free(err);
    err = NULL;

    g_assert_null(image_upload_file(url, "secret", "/no/such/file.png", "x.png", &err));
    g_assert_nonnull(err);
    g_free(err);
    err = NULL;

    g_assert_null(image_upload_all(url, "secret", paths, names, 1, &err));
    g_assert_nonnull(err);
    g_free(err);
    err = NULL;

    char *dead_url = mock_url(srv);
    mock_server_stop(srv);
    g_assert_null(image_upload_file(dead_url, "secret", png, "photo.png", &err));
    g_assert_nonnull(err);
    g_free(err);
    g_free(dead_url);

    g_free(png);
    g_free(url);
    test_rm_rf(dir);
    g_free(dir);
}

// ---------------------------------------------------------------------------
// Tests: offline cache
// ---------------------------------------------------------------------------

static void test_cache_plain(void) {
    char *root = test_temp_dir("notess-cache-plain-");
    char *cachedir = g_build_filename(root, "cache", NULL);
    g_setenv("XDG_CACHE_HOME", cachedir, TRUE);
    char *store = g_build_filename(cachedir, "noteSS", NULL);

    g_assert_cmpint(cache_save_note(NULL), ==, -1);
    g_assert_cmpint(cache_save_note(""), ==, -1);
    g_assert_cmpuint(cache_pending_count(), ==, 0);

    g_assert_cmpint(cache_save_note("hello world"), ==, 0);
    g_assert_cmpuint(cache_pending_count(), ==, 1);
    g_assert_cmpint(cache_save_note("second"), ==, 0);
    g_assert_cmpuint(cache_pending_count(), ==, 2);

    GDir *d = g_dir_open(store, 0, NULL);
    g_assert_nonnull(d);
    const char *name = g_dir_read_name(d);
    g_assert_nonnull(name);
    char *first = g_build_filename(store, name, NULL);
    GStatBuf st;
    g_assert_cmpint(g_stat(first, &st), ==, 0);
    g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
    g_free(first);
    g_dir_close(d);

    MockServer *srv = mock_server_start();
    char *url = mock_url(srv);
    char *endpoint = g_strconcat(url, "/api/v1/memos", NULL);
    mock_set_response(srv, FALSE, 201, "{}");
    cache_flush_sync(endpoint, "tok");
    g_assert_cmpuint(cache_pending_count(), ==, 0);
    g_assert_cmpuint(mock_request_count(srv, "/api/v1/memos"), ==, 2);
    MockRequest *r0 = mock_request_at(srv, 0);
    g_assert_nonnull(strstr(r0->headers, "Authorization: Bearer tok"));
    g_assert_true(test_mem_contains(r0->body, r0->body_len, "hello world"));
    MockRequest *r1 = mock_request_at(srv, 1);
    g_assert_true(test_mem_contains(r1->body, r1->body_len, "second"));
    g_assert_true(test_dir_is_empty(store));

    // Escaping and failure retention.
    mock_reset_requests(srv);
    mock_set_response(srv, FALSE, 500, "nope");
    g_assert_cmpint(cache_save_note("a\"b\\c\nd"), ==, 0);
    cache_flush_sync(endpoint, "tok");
    g_assert_cmpuint(cache_pending_count(), ==, 1);
    g_assert_cmpuint(mock_request_count(srv, "/api/v1/memos"), ==, 1);
    MockRequest *rf = mock_request_at(srv, 0);
    g_assert_true(test_mem_contains(rf->body, rf->body_len, "a\\\"b\\\\c\\nd"));

    mock_reset_requests(srv);
    mock_set_response(srv, FALSE, 201, "{}");
    cache_flush_sync(endpoint, "tok");
    g_assert_cmpuint(cache_pending_count(), ==, 0);
    g_assert_true(test_dir_is_empty(store));

    g_free(endpoint);
    g_free(url);
    mock_server_stop(srv);
    g_free(store);
    g_free(cachedir);
    test_rm_rf(root);
    g_free(root);
}

static void test_cache_images(void) {
    char *root = test_temp_dir("notess-cache-images-");
    char *cachedir = g_build_filename(root, "cache", NULL);
    g_setenv("XDG_CACHE_HOME", cachedir, TRUE);
    char *store = g_build_filename(cachedir, "noteSS", NULL);

    char *src1 = test_write_png(root, "one.png");
    char *src2 = test_write_png(root, "two.png");

    const char *missing[] = {"/no/such/image.png"};
    g_assert_cmpint(cache_save_note_with_images("x", missing, NULL, 1), ==, -1);
    g_assert_cmpuint(cache_pending_count(), ==, 0);

    const char *paths[] = {src1, src2};
    const char *names[] = {"one.png", "two.jpg"};
    g_assert_cmpint(cache_save_note_with_images("hello images", paths, names, 2), ==, 0);
    g_assert_cmpuint(cache_pending_count(), ==, 1);

    GDir *d = g_dir_open(store, 0, NULL);
    g_assert_nonnull(d);
    guint file_count = 0;
    char *txt_path = NULL;
    guint image_count = 0;
    const char *name;
    while ((name = g_dir_read_name(d)) != NULL) {
        file_count++;
        char *full = g_build_filename(store, name, NULL);
        GStatBuf st;
        g_assert_cmpint(g_stat(full, &st), ==, 0);
        g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
        if (g_str_has_suffix(name, ".txt")) {
            txt_path = g_strdup(full);
        } else {
            image_count++;
        }
        g_free(full);
    }
    g_dir_close(d);
    g_assert_cmpuint(file_count, ==, 3);
    g_assert_cmpuint(image_count, ==, 2);
    g_assert_nonnull(txt_path);

    char *content = NULL;
    g_assert_true(g_file_get_contents(txt_path, &content, NULL, NULL));
    g_assert_nonnull(strstr(content, "hello images"));
    g_assert_nonnull(strstr(content, "![one.png](note-"));
    g_assert_nonnull(strstr(content, "-img0.png)"));
    g_assert_nonnull(strstr(content, "![two.jpg](note-"));
    g_assert_nonnull(strstr(content, "-img1.jpg)"));
    g_assert_null(strstr(content, store));
    g_free(content);

    MockServer *srv = mock_server_start();
    char *url = mock_url(srv);
    char *endpoint = g_strconcat(url, "/api/v1/memos", NULL);
    mock_set_response(srv, TRUE, 200, "{\"name\":\"attachments/uploaded\",\"filename\":\"uploaded.png\"}");
    mock_set_response(srv, FALSE, 201, "{}");
    cache_flush_sync(endpoint, "tok");

    g_assert_cmpuint(cache_pending_count(), ==, 0);
    g_assert_cmpuint(mock_request_count(srv, "/api/v1/attachments"), ==, 2);
    g_assert_cmpuint(mock_request_count(srv, "/api/v1/memos"), ==, 1);
    MockRequest *r0 = mock_request_at(srv, 0);
    MockRequest *r1 = mock_request_at(srv, 1);
    MockRequest *r2 = mock_request_at(srv, 2);
    g_assert_cmpstr(r0->path, ==, "/api/v1/attachments");
    g_assert_cmpstr(r1->path, ==, "/api/v1/attachments");
    g_assert_cmpstr(r2->path, ==, "/api/v1/memos");
    g_assert_true(test_mem_contains(r0->body, r0->body_len, "\"filename\":\"one.png\""));
    g_assert_true(test_mem_contains(r1->body, r1->body_len, "\"filename\":\"two.jpg\""));
    g_assert_true(test_mem_contains(r1->body, r1->body_len, "\"type\":\"image/jpeg\""));
    g_assert_true(test_mem_contains(r2->body, r2->body_len,
                                    "![one.png](/file/attachments/uploaded/uploaded.png)"));
    g_assert_true(test_mem_contains(r2->body, r2->body_len,
                                    "![two.jpg](/file/attachments/uploaded/uploaded.png)"));
    g_assert_false(test_mem_contains(r2->body, r2->body_len, "-img0"));
    g_assert_true(test_dir_is_empty(store));
    g_free(txt_path);

    // Retention on upload failure and retry.
    mock_reset_requests(srv);
    mock_set_response(srv, TRUE, 500, "fail");
    const char *one_path[] = {src1};
    const char *one_name[] = {"one.png"};
    g_assert_cmpint(cache_save_note_with_images("retry", one_path, one_name, 1), ==, 0);
    g_assert_cmpuint(cache_pending_count(), ==, 1);
    cache_flush_sync(endpoint, "tok");
    g_assert_cmpuint(cache_pending_count(), ==, 1);
    g_assert_cmpuint(mock_request_count(srv, "/api/v1/attachments"), ==, 1);
    g_assert_cmpuint(mock_request_count(srv, "/api/v1/memos"), ==, 0);

    mock_reset_requests(srv);
    mock_set_response(srv, TRUE, 200, "{\"name\":\"attachments/retry\",\"filename\":\"one.png\"}");
    cache_flush_sync(endpoint, "tok");
    g_assert_cmpuint(cache_pending_count(), ==, 0);
    g_assert_true(test_dir_is_empty(store));

    // Attachment-only note (empty text).
    g_assert_cmpint(cache_save_note_with_images("", one_path, one_name, 1), ==, 0);
    g_assert_cmpuint(cache_pending_count(), ==, 1);
    mock_reset_requests(srv);
    mock_set_response(srv, TRUE, 200, "{\"name\":\"attachments/only\",\"filename\":\"one.png\"}");
    cache_flush_sync(endpoint, "tok");
    g_assert_cmpuint(cache_pending_count(), ==, 0);
    MockRequest *only_memo = mock_request_at(srv, 1);
    g_assert_nonnull(only_memo);
    g_assert_true(test_mem_contains(only_memo->body, only_memo->body_len,
                                    "![one.png](/file/attachments/only/one.png)"));
    g_assert_true(test_dir_is_empty(store));

    g_free(endpoint);
    g_free(url);
    mock_server_stop(srv);
    g_free(src1);
    g_free(src2);
    g_free(store);
    g_free(cachedir);
    test_rm_rf(root);
    g_free(root);
}

typedef struct {
    volatile gboolean done;
    gboolean on_main_thread;
} AsyncCtx;

static void async_done_cb(void *data) {
    AsyncCtx *c = data;
    c->done = TRUE;
    c->on_main_thread = g_main_context_is_owner(NULL);
}

static void test_cache_async(void) {
    char *root = test_temp_dir("notess-cache-async-");
    char *cachedir = g_build_filename(root, "cache", NULL);
    g_setenv("XDG_CACHE_HOME", cachedir, TRUE);
    char *store = g_build_filename(cachedir, "noteSS", NULL);

    MockServer *srv = mock_server_start();
    char *url = mock_url(srv);
    char *endpoint = g_strconcat(url, "/api/v1/memos", NULL);
    mock_set_response(srv, FALSE, 201, "{}");

    AsyncCtx ctx = {0};
    cache_flush_async_done(endpoint, "tok", NULL, NULL); // empty cache shortcut
    g_assert_cmpuint(cache_pending_count(), ==, 0);

    g_assert_cmpint(cache_save_note("async note"), ==, 0);
    cache_flush_async_done(endpoint, "tok", async_done_cb, &ctx);
    WAIT_FOR(ctx.done, 3000);
    g_assert_true(ctx.done);
    g_assert_true(ctx.on_main_thread);
    g_assert_cmpuint(cache_pending_count(), ==, 0);
    g_assert_cmpuint(mock_request_count(srv, "/api/v1/memos"), ==, 1);

    g_assert_cmpint(cache_save_note("async note 2"), ==, 0);
    cache_flush_async(endpoint, "tok");
    WAIT_FOR(cache_pending_count() == 0, 3000);
    g_assert_cmpuint(cache_pending_count(), ==, 0);
    g_assert_cmpuint(mock_request_count(srv, "/api/v1/memos"), ==, 2);

    g_free(endpoint);
    g_free(url);
    mock_server_stop(srv);
    g_free(store);
    g_free(cachedir);
    test_rm_rf(root);
    g_free(root);
}

// ---------------------------------------------------------------------------
// Tests: main UI flow
// ---------------------------------------------------------------------------

typedef struct {
    MainUI ui;
    GtkWidget *window_widget;
} TestUI;

static gboolean test_prevent_close(GtkWindow *win, gpointer data) {
    (void)win;
    (void)data;
    return TRUE;
}

static TestUI *test_ui_new(const char *memo_url, const char *token, gboolean with_preview) {
    TestUI *t = g_new0(TestUI, 1);
    t->ui.attachments = g_ptr_array_new();
    t->window_widget = gtk_window_new();
    g_object_ref_sink(t->window_widget);
    g_signal_connect(t->window_widget, "close-request", G_CALLBACK(test_prevent_close), NULL);
    t->ui.window = GTK_WINDOW(t->window_widget);
    t->ui.text_view = GTK_TEXT_VIEW(gtk_text_view_new());
    gtk_window_set_child(t->ui.window, GTK_WIDGET(t->ui.text_view));
    t->ui.send_button = GTK_BUTTON(gtk_button_new_with_label("Send"));
    g_object_ref_sink(t->ui.send_button);
    snprintf(t->ui.cfg.memos_url, sizeof(t->ui.cfg.memos_url), "%s", memo_url);
    snprintf(t->ui.cfg.access_token, sizeof(t->ui.cfg.access_token), "%s", token);
    if (with_preview) {
        t->ui.preview_scroll = gtk_scrolled_window_new();
        g_object_ref_sink(t->ui.preview_scroll);
        t->ui.preview_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(t->ui.preview_scroll),
                                      t->ui.preview_box);
    }
    g_object_set_data(G_OBJECT(t->ui.window), "notess-ui", &t->ui);
    return t;
}

static void test_ui_free(TestUI *t) {
    g_object_set_data(G_OBJECT(t->ui.window), "notess-ui", NULL);
    while (t->ui.attachments->len > 0) {
        UiAttachment *ua = g_ptr_array_index(t->ui.attachments, t->ui.attachments->len - 1);
        on_remove_attachment(NULL, ua);
    }
    g_ptr_array_free(t->ui.attachments, TRUE);
    if (t->ui.preview_scroll != NULL) {
        if (gtk_widget_get_first_child(t->ui.preview_scroll) != NULL)
            gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(t->ui.preview_scroll), NULL);
        g_object_unref(t->ui.preview_scroll);
    }
    gtk_window_destroy(t->ui.window);
    g_object_unref(t->ui.window);
    g_object_unref(t->ui.send_button);
    g_free(t);
}

static void test_ui_preview_and_send(void) {
    if (!have_gtk) {
        g_test_skip("No GTK display available");
        return;
    }

    char *root = test_temp_dir("notess-ui-send-");
    char *cachedir = g_build_filename(root, "cache", NULL);
    g_setenv("XDG_CACHE_HOME", cachedir, TRUE);
    char *src = test_write_png(root, "attached.png");

    TestUI *t = test_ui_new("http://127.0.0.1:1", "tok", TRUE);

    char *err = NULL;
    ImageItem *item1 = image_item_from_file(src, &err);
    g_assert_null(err);
    g_assert_nonnull(item1);
    add_attachment(&t->ui, item1);
    g_assert_cmpuint(t->ui.attachments->len, ==, 1);
    g_assert_true(gtk_widget_get_visible(t->ui.preview_scroll));
    g_assert_cmpuint(test_box_children(t->ui.preview_box), ==, 1);

    ImageItem *item2 = image_item_from_file(src, &err);
    g_assert_null(err);
    g_assert_nonnull(item2);
    add_attachment(&t->ui, item2);
    g_assert_cmpuint(t->ui.attachments->len, ==, 2);
    g_assert_cmpuint(test_box_children(t->ui.preview_box), ==, 2);

    UiAttachment *first = g_ptr_array_index(t->ui.attachments, 0);
    on_remove_attachment(NULL, first);
    g_assert_cmpuint(t->ui.attachments->len, ==, 1);
    g_assert_true(g_file_test(src, G_FILE_TEST_EXISTS));
    UiAttachment *last = g_ptr_array_index(t->ui.attachments, 0);
    on_remove_attachment(NULL, last);
    g_assert_cmpuint(t->ui.attachments->len, ==, 0);
    g_assert_false(gtk_widget_get_visible(t->ui.preview_scroll));

    // Online send with one image.
    MockServer *srv = mock_server_start();
    char *url = mock_url(srv);
    snprintf(t->ui.cfg.memos_url, sizeof(t->ui.cfg.memos_url), "%s", url);
    mock_set_response(srv, TRUE, 200, "{\"name\":\"attachments/fake\",\"filename\":\"attached.png\"}");
    mock_set_response(srv, FALSE, 201, "{}");

    ImageItem *item3 = image_item_from_file(src, &err);
    g_assert_nonnull(item3);
    add_attachment(&t->ui, item3);
    GtkTextBuffer *buf = gtk_text_view_get_buffer(t->ui.text_view);
    gtk_text_buffer_set_text(buf, "hello with image", -1);

    submit_note(&t->ui);
    WAIT_FOR(mock_request_count(srv, "/api/v1/memos") >= 1 &&
                 gtk_widget_get_sensitive(GTK_WIDGET(t->ui.send_button)),
             3000);
    g_assert_cmpuint(mock_request_count(srv, "/api/v1/attachments"), ==, 1);
    g_assert_cmpuint(mock_request_count(srv, "/api/v1/memos"), ==, 1);
    MockRequest *memo = mock_request_at(srv, 1);
    g_assert_nonnull(memo);
    g_assert_true(test_mem_contains(memo->body, memo->body_len, "hello with image"));
    g_assert_true(test_mem_contains(memo->body, memo->body_len,
                                    "![attached.png](/file/attachments/fake/attached.png)"));
    g_assert_cmpuint(cache_pending_count(), ==, 0);
    test_ui_free(t);

    // Offline fallback with image: memo POST fails, cache keeps note and image.
    TestUI *t2 = test_ui_new(url, "tok", TRUE);
    mock_reset_requests(srv);
    mock_set_response(srv, TRUE, 200, "{\"name\":\"attachments/fake\",\"filename\":\"attached.png\"}");
    mock_set_response(srv, FALSE, 500, "down");
    ImageItem *item4 = image_item_from_file(src, &err);
    g_assert_nonnull(item4);
    add_attachment(&t2->ui, item4);
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(t2->ui.text_view), "offline image", -1);
    submit_note(&t2->ui);
    WAIT_FOR(cache_pending_count() >= 1, 3000);
    g_assert_cmpuint(cache_pending_count(), ==, 1);
    g_assert_cmpuint(mock_request_count(srv, "/api/v1/memos"), ==, 1);
    test_destroy_other_windows(t2->ui.window, NULL);

    char *store = g_build_filename(cachedir, "noteSS", NULL);
    GDir *cd = g_dir_open(store, 0, NULL);
    g_assert_nonnull(cd);
    guint files = 0;
    gboolean found_txt = FALSE;
    gboolean found_img = FALSE;
    const char *cname;
    while ((cname = g_dir_read_name(cd)) != NULL) {
        files++;
        if (g_str_has_suffix(cname, ".txt"))
            found_txt = TRUE;
        else
            found_img = TRUE;
    }
    g_dir_close(cd);
    g_assert_cmpuint(files, ==, 2);
    g_assert_true(found_txt);
    g_assert_true(found_img);
    test_ui_free(t2);

    // Attachment upload failure also caches locally and skips memo POST.
    TestUI *t3 = test_ui_new(url, "tok", TRUE);
    mock_reset_requests(srv);
    mock_set_response(srv, TRUE, 500, "no upload");
    ImageItem *item5 = image_item_from_file(src, &err);
    g_assert_nonnull(item5);
    add_attachment(&t3->ui, item5);
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(t3->ui.text_view), "upload fails", -1);
    submit_note(&t3->ui);
    WAIT_FOR(cache_pending_count() >= 2, 3000);
    g_assert_cmpuint(cache_pending_count(), ==, 2);
    g_assert_cmpuint(mock_request_count(srv, "/api/v1/memos"), ==, 0);
    test_destroy_other_windows(t3->ui.window, NULL);
    test_ui_free(t3);

    g_free(store);
    g_free(url);
    mock_server_stop(srv);
    g_free(src);
    g_free(cachedir);
    test_rm_rf(root);
    g_free(root);
}

static void test_ui_keys_and_setup(void) {
    if (!have_gtk) {
        g_test_skip("No GTK display available");
        return;
    }

    char *root = test_temp_dir("notess-ui-keys-");
    char *cachedir = g_build_filename(root, "cache", NULL);
    char *cfgdir = g_build_filename(root, "config", NULL);
    g_setenv("XDG_CACHE_HOME", cachedir, TRUE);
    g_setenv("XDG_CONFIG_HOME", cfgdir, TRUE);

    MockServer *srv = mock_server_start();
    char *url = mock_url(srv);
    mock_set_response(srv, FALSE, 201, "{}");

    // Escape closes the window; Ctrl+Enter submits.
    TestUI *t = test_ui_new(url, "tok", TRUE);
    gtk_window_present(t->ui.window);
    test_pump();
    g_assert_true(on_text_key_pressed(NULL, GDK_KEY_Escape, 0, 0, &t->ui));
    test_ui_free(t);

    TestUI *t2 = test_ui_new(url, "tok", TRUE);
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(t2->ui.text_view), "send key", -1);
    g_assert_true(on_text_key_pressed(NULL, GDK_KEY_Return, 0, GDK_CONTROL_MASK, &t2->ui));
    WAIT_FOR(mock_request_count(srv, "/api/v1/memos") >= 1 &&
                 gtk_widget_get_sensitive(GTK_WIDGET(t2->ui.send_button)),
             3000);
    g_assert_cmpuint(mock_request_count(srv, "/api/v1/memos"), ==, 1);
    test_ui_free(t2);

    // Smart Ctrl+V: text returns FALSE, image is read asynchronously.
    TestUI *t3 = test_ui_new(url, "tok", TRUE);
    gtk_window_present(t3->ui.window);
    test_pump();
    GdkClipboard *clip = gtk_widget_get_clipboard(GTK_WIDGET(t3->ui.text_view));
    gdk_clipboard_set_text(clip, "plain");
    g_assert_false(image_clipboard_has_image(GTK_WIDGET(t3->ui.text_view)));
    g_assert_false(on_text_key_pressed(NULL, GDK_KEY_v, 0, GDK_CONTROL_MASK, &t3->ui));

    char *png = test_write_png(root, "clip.png");
    char *err = NULL;
    ImageItem *src_item = image_item_from_file(png, &err);
    g_assert_null(err);
    g_assert_nonnull(src_item);
    gdk_clipboard_set_texture(clip, image_item_get_texture(src_item));
    g_assert_true(on_text_key_pressed(NULL, GDK_KEY_v, 0, GDK_CONTROL_MASK, &t3->ui));
    WAIT_FOR(t3->ui.attachments->len == 1, 3000);
    g_assert_cmpuint(t3->ui.attachments->len, ==, 1);
    UiAttachment *ua = g_ptr_array_index(t3->ui.attachments, 0);
    g_assert_cmpstr(image_item_get_filename(ua->item), ==, "clipboard.png");
    image_item_free(src_item);
    g_free(png);
    test_ui_free(t3);

    // Main window startup flush branch.
    mock_reset_requests(srv);
    char *store = g_build_filename(cachedir, "noteSS", NULL);
    g_assert_cmpint(cache_save_note("startup cached"), ==, 0);
    g_assert_cmpuint(cache_pending_count(), ==, 1);

    GError *gerr = NULL;
    GtkApplication *app = gtk_application_new("org.notess.test", G_APPLICATION_NON_UNIQUE);
    g_assert_true(g_application_register(G_APPLICATION(app), NULL, &gerr));
    g_assert_no_error(gerr);

    AppConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.memos_url, sizeof(cfg.memos_url), "%s", url);
    snprintf(cfg.access_token, sizeof(cfg.access_token), "%s", "tok");
    build_main_window(app, &cfg);
    WAIT_FOR(cache_pending_count() == 0, 3000);
    g_assert_cmpuint(cache_pending_count(), ==, 0);
    g_assert_cmpuint(mock_request_count(srv, "/api/v1/memos"), ==, 1);
    GList *wins = g_list_copy(gtk_application_get_windows(app));
    for (GList *l = wins; l != NULL; l = l->next)
        gtk_window_destroy(GTK_WINDOW(l->data));
    g_list_free(wins);
    test_pump();

    // Setup window construction and save flow.
    build_setup_window(app, NULL);
    g_assert_nonnull(gtk_application_get_windows(app));
    wins = g_list_copy(gtk_application_get_windows(app));
    for (GList *l = wins; l != NULL; l = l->next)
        gtk_window_destroy(GTK_WINDOW(l->data));
    g_list_free(wins);

    SetupUI su;
    memset(&su, 0, sizeof(su));
    su.app = app;
    su.window = GTK_WINDOW(gtk_window_new());
    su.url_entry = GTK_ENTRY(gtk_entry_new());
    su.token_entry = GTK_ENTRY(gtk_entry_new());
    gtk_editable_set_text(GTK_EDITABLE(su.url_entry), " https://setup.example/ ");
    gtk_editable_set_text(GTK_EDITABLE(su.token_entry), " setup-token ");
    on_setup_save(NULL, &su);
    char *cpath = config_file_path();
    AppConfig scfg;
    g_assert_true(config_load(cpath, &scfg));
    g_assert_cmpstr(scfg.memos_url, ==, "https://setup.example");
    g_assert_cmpstr(scfg.access_token, ==, "setup-token");
    g_free(cpath);
    wins = g_list_copy(gtk_application_get_windows(app));
    for (GList *l = wins; l != NULL; l = l->next)
        gtk_window_destroy(GTK_WINDOW(l->data));
    g_list_free(wins);
    test_pump();

    g_object_unref(app);
    test_destroy_all_windows();
    g_free(store);
    g_free(url);
    mock_server_stop(srv);
    g_free(cachedir);
    g_free(cfgdir);
    test_rm_rf(root);
    g_free(root);
}

static void test_errors_and_setup_validation(void) {
    if (!have_gtk) {
        g_test_skip("No GTK display available");
        return;
    }

    char *root = test_temp_dir("notess-errors-");
    char *cfgdir = g_build_filename(root, "config", NULL);
    char *not_a_dir = g_build_filename(root, "not_a_dir", NULL);
    g_setenv("XDG_CONFIG_HOME", cfgdir, TRUE);
    g_assert_true(g_file_set_contents(not_a_dir, "x", 1, NULL));
    g_setenv("XDG_CACHE_HOME", not_a_dir, TRUE);

    // Cache write failure paths.
    g_assert_cmpint(cache_save_note("cannot save"), ==, -1);
    const char *png_src[] = {"/no/such/file.png"};
    g_assert_cmpint(cache_save_note_with_images("x", png_src, NULL, 1), ==, -1);
    g_assert_cmpint(cache_save_note_with_images("x", NULL, NULL, 1), ==, -1);
    g_assert_cmpint(cache_save_note_with_images("x", NULL, NULL, 0), ==, -1);
    g_assert_cmpuint(cache_pending_count(), ==, 0);

    // Setup validation: empty fields must not write config.
    GtkApplication *app = gtk_application_new("org.notess.test.errors", G_APPLICATION_NON_UNIQUE);
    SetupUI su;
    memset(&su, 0, sizeof(su));
    su.app = app;
    su.window = GTK_WINDOW(gtk_window_new());
    su.url_entry = GTK_ENTRY(gtk_entry_new());
    su.token_entry = GTK_ENTRY(gtk_entry_new());
    gtk_editable_set_text(GTK_EDITABLE(su.url_entry), "   ");
    gtk_editable_set_text(GTK_EDITABLE(su.token_entry), "");
    on_setup_save(NULL, &su);
    char *cpath = config_file_path();
    g_assert_false(g_file_test(cpath, G_FILE_TEST_EXISTS));
    g_free(cpath);
    test_destroy_all_windows();

    // Error dialog when both sending and local cache fail (HTTP error).
    MockServer *srv = mock_server_start();
    char *url = mock_url(srv);
    mock_set_response(srv, FALSE, 500, "broken");
    TestUI *t = test_ui_new(url, "tok", TRUE);
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(t->ui.text_view), "cannot cache", -1);
    submit_note(&t->ui);
    WAIT_FOR(gtk_widget_get_sensitive(GTK_WIDGET(t->ui.send_button)), 3000);
    g_assert_true(gtk_widget_get_sensitive(GTK_WIDGET(t->ui.send_button)));
    test_destroy_other_windows(t->ui.window, NULL);
    test_ui_free(t);

    // Error dialog when the server is unreachable and cache also fails.
    TestUI *t2 = test_ui_new("http://127.0.0.1:1", "tok", TRUE);
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(t2->ui.text_view), "offline no cache", -1);
    submit_note(&t2->ui);
    WAIT_FOR(gtk_widget_get_sensitive(GTK_WIDGET(t2->ui.send_button)), 3000);
    g_assert_true(gtk_widget_get_sensitive(GTK_WIDGET(t2->ui.send_button)));
    test_destroy_other_windows(t2->ui.window, NULL);
    test_ui_free(t2);

    g_free(url);
    mock_server_stop(srv);
    g_object_unref(app);
    g_free(not_a_dir);
    g_free(cfgdir);
    test_rm_rf(root);
    g_free(root);
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    curl_global_init(CURL_GLOBAL_DEFAULT);
    have_gtk = gtk_init_check();

    g_test_add_func("/helpers/config", test_helpers_and_config);
    g_test_add_func("/image/item_clipboard", test_image_item_and_clipboard);
    g_test_add_func("/image/upload", test_image_upload);
    g_test_add_func("/cache/plain", test_cache_plain);
    g_test_add_func("/cache/images", test_cache_images);
    g_test_add_func("/cache/async", test_cache_async);
    g_test_add_func("/ui/preview_send", test_ui_preview_and_send);
    g_test_add_func("/ui/keys_setup", test_ui_keys_and_setup);
    g_test_add_func("/ui/errors", test_errors_and_setup_validation);

    int status = g_test_run();
    curl_global_cleanup();
    return status;
}
