// noteSS offline cache implementation. See cache.h for the API.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "cache.h"
#include "image.h"

#include <curl/curl.h>
#include <dirent.h>
#include <glib.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define CACHE_SUBDIR "/noteSS"
#define CACHE_SUFFIX ".txt"
#define CACHE_TEXT_MAX (256 * 1024)
#define FLUSH_TIMEOUT_SEC 5L // fail fast, same as the foreground send timeout

// Serializes blocking flushes: the startup background flush and the
// post-send flush in main.c may otherwise upload the same file twice.
static pthread_mutex_t flush_mutex = PTHREAD_MUTEX_INITIALIZER;
static unsigned int cache_note_counter = 0;

static gint cmp_filenames(gconstpointer a, gconstpointer b);

// Resolve cache dir: $XDG_CACHE_HOME/noteSS, fallback to ~/.cache/noteSS.
// Caller frees the result with g_free().
static char *cache_dir_path(void) {
    const char *xdg = g_getenv("XDG_CACHE_HOME");
    char base[PATH_MAX];

    if (xdg != NULL && xdg[0] != '\0') {
        snprintf(base, sizeof(base), "%s", xdg);
    } else {
        const char *home = g_getenv("HOME");
        if (home == NULL || home[0] == '\0')
            home = g_get_home_dir();
        if (home == NULL)
            return NULL;
        snprintf(base, sizeof(base), "%s/.cache", home);
    }

    return g_strconcat(base, CACHE_SUBDIR, NULL);
}

// Create the cache dir (mode 0700) if missing. Returns 0 on success.
static int cache_ensure_dir(char *dir) {
    g_mkdir_with_parents(dir, 0700);
    chmod(dir, 0700); // enforce even if the dir already existed
    return 0;
}

int cache_save_note(const char *text) {
    if (text == NULL || text[0] == '\0')
        return -1;

    char *dir = cache_dir_path();
    if (dir == NULL)
        return -1;
    cache_ensure_dir(dir);

    // Unique name: note-<epoch>-<pid>-<counter>.txt
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/note-%ld-%d-%u%s", dir, (long)time(NULL),
             (int)getpid(), cache_note_counter++, CACHE_SUFFIX);
    g_free(dir);

    FILE *f = fopen(path, "w");
    if (f == NULL)
        return -1;
    size_t len = strlen(text);
    if (len > CACHE_TEXT_MAX)
        len = CACHE_TEXT_MAX;
    size_t written = fwrite(text, 1, len, f);
    fclose(f);
    if (written != len) {
        unlink(path);
        return -1;
    }
    chmod(path, 0600);
    return 0;
}

static const char *cache_image_ext(const char *name) {
    static const char *const allowed[] = {
        ".png", ".jpg", ".jpeg", ".webp", ".gif", ".bmp", ".tif", ".tiff", NULL
    };
    if (name == NULL)
        return ".png";
    const char *dot = strrchr(name, '.');
    if (dot == NULL)
        return ".png";
    for (size_t i = 0; allowed[i] != NULL; i++) {
        if (g_ascii_strcasecmp(dot, allowed[i]) == 0)
            return allowed[i];
    }
    return ".png";
}

static int cache_copy_file(const char *src_path, const char *dst_path) {
    FILE *src = fopen(src_path, "rb");
    if (src == NULL)
        return -1;
    FILE *dst = fopen(dst_path, "wb");
    if (dst == NULL) {
        fclose(src);
        return -1;
    }
    char buf[8192];
    int ok = 1;
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), src)) > 0) {
        if (fwrite(buf, 1, n, dst) != n) {
            ok = 0;
            break;
        }
    }
    if (ferror(src))
        ok = 0;
    fclose(src);
    if (fclose(dst) != 0)
        ok = 0;
    if (!ok) {
        unlink(dst_path);
        return -1;
    }
    chmod(dst_path, 0600);
    return 0;
}

static char *cache_alt_name(const char *name, const char *path) {
    const char *src = (name != NULL && name[0] != '\0') ? name : path;
    if (src == NULL || src[0] == '\0')
        src = "image.png";
    char *alt = g_path_get_basename(src);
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

int cache_save_note_with_images(const char *text,
                                const char *const *image_paths,
                                const char *const *image_names,
                                size_t count) {
    if (count == 0)
        return cache_save_note(text);
    if (image_paths == NULL)
        return -1;
    if (text == NULL)
        text = "";
    for (size_t i = 0; i < count; i++) {
        if (image_paths[i] == NULL || image_paths[i][0] == '\0')
            return -1;
    }

    char *dir = cache_dir_path();
    if (dir == NULL)
        return -1;
    cache_ensure_dir(dir);

    char base[128];
    snprintf(base, sizeof(base), "note-%ld-%d-%u", (long)time(NULL),
             (int)getpid(), cache_note_counter++);

    char **copied = g_new0(char *, count);
    int failed = 0;
    for (size_t i = 0; i < count; i++) {
        const char *name = image_names != NULL ? image_names[i] : image_paths[i];
        const char *ext = cache_image_ext(name);
        copied[i] = g_strdup_printf("%s/%s-img%zu%s", dir, base, i, ext);
        if (cache_copy_file(image_paths[i], copied[i]) != 0) {
            failed = 1;
            break;
        }
    }

    GString *content = NULL;
    char *note_path = NULL;
    if (!failed) {
        content = g_string_new(text);
        for (size_t i = 0; i < count; i++) {
            char *alt = cache_alt_name(image_names != NULL ? image_names[i] : NULL,
                                       image_paths[i]);
            const char *rel = strrchr(copied[i], '/');
            rel = rel != NULL ? rel + 1 : copied[i];
            if (content->len > 0 && content->str[content->len - 1] != '\n')
                g_string_append_c(content, '\n');
            g_string_append_printf(content, "![%s](%s)", alt, rel);
            g_free(alt);
        }
        note_path = g_strdup_printf("%s/%s%s", dir, base, CACHE_SUFFIX);
        FILE *f = fopen(note_path, "w");
        if (f == NULL) {
            failed = 1;
        } else {
            size_t len = content->len;
            size_t written = fwrite(content->str, 1, len, f);
            if (fclose(f) != 0 || written != len) {
                unlink(note_path);
                failed = 1;
            } else {
                chmod(note_path, 0600);
            }
        }
    }

    if (failed) {
        for (size_t i = 0; i < count; i++) {
            if (copied[i] != NULL)
                unlink(copied[i]);
        }
        if (note_path != NULL)
            unlink(note_path);
    }

    if (content != NULL)
        g_string_free(content, TRUE);
    g_free(note_path);
    for (size_t i = 0; i < count; i++)
        g_free(copied[i]);
    g_free(copied);
    g_free(dir);
    return failed ? -1 : 0;
}

// Collect full paths of cached notes, sorted oldest-first (by name).
// Returns a NULL-terminated array; caller frees it with g_strfreev().
// Returns NULL when empty or on error.
static char **cache_list_files(void) {
    char *dir = cache_dir_path();
    if (dir == NULL)
        return NULL;

    DIR *d = opendir(dir);
    if (d == NULL) {
        g_free(dir);
        return NULL;
    }

    GPtrArray *arr = g_ptr_array_new();
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        size_t nlen = strlen(ent->d_name);
        size_t slen = strlen(CACHE_SUFFIX);
        if (nlen <= slen)
            continue;
        if (strcmp(ent->d_name + nlen - slen, CACHE_SUFFIX) != 0)
            continue;
        g_ptr_array_add(arr, g_build_filename(dir, ent->d_name, NULL));
    }
    closedir(d);
    g_free(dir);

    if (arr->len == 0) {
        g_ptr_array_free(arr, TRUE);
        return NULL;
    }
    g_ptr_array_sort(arr, cmp_filenames);
    g_ptr_array_add(arr, NULL);
    return (char **)g_ptr_array_free(arr, FALSE);
}

static gint cmp_filenames(gconstpointer a, gconstpointer b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

size_t cache_pending_count(void) {
    char **files = cache_list_files();
    if (files == NULL)
        return 0;
    size_t n = 0;
    while (files[n] != NULL)
        n++;
    g_strfreev(files);
    return n;
}

// Read a whole cached note (up to CACHE_TEXT_MAX). Caller frees with free().
static char *cache_read_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return NULL;
    char *buf = malloc(CACHE_TEXT_MAX + 1);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, CACHE_TEXT_MAX, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

// Escape text for embedding inside a JSON string. Caller frees the result.
static char *cache_json_escape(const char *s) {
    size_t n = strlen(s);
    size_t cap = n * 6 + 1; // worst case: every byte becomes \u00XX
    char *out = malloc(cap);
    if (out == NULL)
        return NULL;

    size_t j = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':
            out[j++] = '\\';
            out[j++] = '"';
            break;
        case '\\':
            out[j++] = '\\';
            out[j++] = '\\';
            break;
        case '\n':
            out[j++] = '\\';
            out[j++] = 'n';
            break;
        case '\r':
            out[j++] = '\\';
            out[j++] = 'r';
            break;
        case '\t':
            out[j++] = '\\';
            out[j++] = 't';
            break;
        default:
            if (c < 0x20) {
                j += (size_t)snprintf(out + j, cap - j, "\\u%04x", c);
            } else {
                out[j++] = (char)c;
            }
            break;
        }
    }
    out[j] = '\0';
    return out;
}

// Discard server response body (we only care about the HTTP status).
static size_t cache_discard_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    (void)ptr;
    (void)userdata;
    return size * nmemb;
}

// POST one note. Returns TRUE on HTTP 200/201.
static gboolean cache_post_note(const char *endpoint, const char *token, const char *text) {
    char *esc = cache_json_escape(text);
    if (esc == NULL)
        return FALSE;
    char *body = g_strdup_printf("{\"content\": \"%s\"}", esc);
    free(esc);
    if (body == NULL)
        return FALSE;

    CURL *curl = curl_easy_init();
    if (curl == NULL) {
        g_free(body);
        return FALSE;
    }

    struct curl_slist *headers = NULL;
    char *auth = g_strdup_printf("Authorization: Bearer %s", token);
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, auth);

    curl_easy_setopt(curl, CURLOPT_URL, endpoint);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, cache_discard_cb);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, FLUSH_TIMEOUT_SEC);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "noteSS/1.1.0");

    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    if (rc == CURLE_OK)
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    g_free(auth);
    g_free(body);

    return rc == CURLE_OK && (code == 200 || code == 201);
}

typedef struct {
    char *endpoint;
    char *token;
    void (*done)(void *data);
    void *data;
} FlushJob;

typedef struct {
    void (*done)(void *data);
    void *data;
} FlushDone;

// Runs on the GTK main thread: notify the caller, then drop the wrapper.
static gboolean flush_done_idle(gpointer data) {
    FlushDone *d = data;
    d->done(d->data);
    free(d);
    return G_SOURCE_REMOVE;
}

static char *cache_base_url(const char *endpoint) {
    const char *suffix = "/api/v1/memos";
    size_t elen = strlen(endpoint);
    size_t slen = strlen(suffix);
    if (elen >= slen && strcmp(endpoint + elen - slen, suffix) == 0)
        return g_strndup(endpoint, elen - slen);
    return g_strdup(endpoint);
}

// Replace relative markdown image links with uploaded Memos links.
// Appends local image paths that were uploaded to used_files.
static gboolean cache_rewrite_images(const char *dir, const char *text,
                                     const char *base_url, const char *token,
                                     char **out_text, GPtrArray *used_files) {
    GString *out = g_string_new(NULL);
    const char *p = text;
    *out_text = NULL;

    while (*p != '\0') {
        const char *start = strstr(p, "![");
        if (start == NULL) {
            g_string_append(out, p);
            break;
        }
        g_string_append_len(out, p, start - p);

        const char *rb = strchr(start + 2, ']');
        if (rb == NULL || rb[1] != '(') {
            g_string_append_c(out, '!');
            p = start + 1;
            continue;
        }
        const char *rp = strchr(rb + 2, ')');
        if (rp == NULL) {
            g_string_append(out, start);
            break;
        }

        char *alt = g_strndup(start + 2, (gsize)(rb - (start + 2)));
        char *target = g_strndup(rb + 2, (gsize)(rp - (rb + 2)));
        gboolean relative = target[0] != '\0' && target[0] != '/' &&
                            strchr(target, '/') == NULL &&
                            strchr(target, '\\') == NULL &&
                            strchr(target, ':') == NULL;

        char *link = NULL;
        gboolean ok = TRUE;
        if (relative) {
            char *local = g_build_filename(dir, target, NULL);
            if (g_file_test(local, G_FILE_TEST_IS_REGULAR)) {
                char *err = NULL;
                const char *fname = (alt != NULL && alt[0] != '\0') ? alt : target;
                link = image_upload_file(base_url, token, local, fname, &err);
                if (link == NULL) {
                    g_free(err);
                    ok = FALSE;
                } else {
                    g_ptr_array_add(used_files, g_strdup(local));
                }
            }
            g_free(local);
        }
        if (!ok) {
            g_free(alt);
            g_free(target);
            g_string_free(out, TRUE);
            return FALSE;
        }
        if (link != NULL)
            g_string_append(out, link);
        else
            g_string_append_len(out, start, (gsize)(rp + 1 - start));
        g_free(link);
        g_free(alt);
        g_free(target);
        p = rp + 1;
    }

    *out_text = g_string_free(out, FALSE);
    return TRUE;
}

// Upload every cached note in order; delete each file on success.
// Failures are left in the cache for the next launch.
void cache_flush_sync(const char *endpoint, const char *token) {
    if (endpoint == NULL || token == NULL)
        return;

    pthread_mutex_lock(&flush_mutex);
    char **files = cache_list_files();
    if (files != NULL) {
        char *base_url = cache_base_url(endpoint);
        for (size_t i = 0; files[i] != NULL; i++) {
            char *text = cache_read_file(files[i]);
            if (text == NULL)
                continue; // unreadable file: keep it, try the next one
            char *dir = g_path_get_dirname(files[i]);
            GPtrArray *used = g_ptr_array_new_with_free_func(g_free);
            char *rewritten = NULL;
            if (cache_rewrite_images(dir, text, base_url, token, &rewritten, used) &&
                cache_post_note(endpoint, token, rewritten)) {
                unlink(files[i]); // uploaded: drop note and its images
                for (guint j = 0; j < used->len; j++)
                    unlink(g_ptr_array_index(used, j));
            }
            g_free(rewritten);
            g_ptr_array_free(used, TRUE);
            g_free(dir);
            free(text);
        }
        g_free(base_url);
        g_strfreev(files);
    }
    pthread_mutex_unlock(&flush_mutex);
}

static void *flush_thread_func(void *arg) {
    FlushJob *job = arg;
    cache_flush_sync(job->endpoint, job->token);
    if (job->done != NULL) {
        // Schedule the notification on the main thread (never blocks here).
        FlushDone *d = malloc(sizeof(*d));
        if (d != NULL) {
            d->done = job->done;
            d->data = job->data;
            g_idle_add(flush_done_idle, d);
        }
    }

    g_free(job->endpoint);
    g_free(job->token);
    free(job);
    return NULL;
}

void cache_flush_async(const char *endpoint, const char *token) {
    cache_flush_async_done(endpoint, token, NULL, NULL);
}

void cache_flush_async_done(const char *endpoint, const char *token,
                            void (*done)(void *data), void *data) {
    if (endpoint == NULL || token == NULL)
        return;
    if (done == NULL && cache_pending_count() == 0)
        return; // nothing to do and nobody to notify

    FlushJob *job = malloc(sizeof(*job));
    if (job == NULL)
        return;
    job->endpoint = g_strdup(endpoint);
    job->token = g_strdup(token);
    job->done = done;
    job->data = data;

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, flush_thread_func, job) != 0) {
        g_free(job->endpoint);
        g_free(job->token);
        free(job);
    }
    pthread_attr_destroy(&attr);
}
