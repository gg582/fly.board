#ifndef DOCKER_BLOG_UTILS_H
#define DOCKER_BLOG_UTILS_H

#include <stddef.h>
#include <stdbool.h>
#include <cwist/core/db/sql.h>

#include "media_preview.h"

char *url_decode(const char *src);
char *file_read(const char *path, size_t *out_len);
bool file_write(const char *path, const void *data, size_t len);
bool dir_ensure(const char *path);
const char *mime_type(const char *filename);

char *generate_slug(const char *title);

/* Simple multipart/form-data parser */
typedef struct form_field {
    char *name;
    char *filename;
    char *content_type;
    char *data;
    size_t len;
    size_t file_size;
    bool is_temp_file;
    bool persisted;
    struct form_field *next;
} form_field_t;

form_field_t *multipart_parse(const char *body, size_t body_len, const char *boundary);
void multipart_free(form_field_t *fields);
form_field_t *form_find(form_field_t *fields, const char *name);

/* File upload result */
typedef struct {
    bool ok;
    int file_id;
    char filename[256];
    char mime_type[128];
    char url[512];
    char html[1536];
    size_t file_size;
    char file_path[512];
    char error[256];
} upload_result_t;

bool mime_type_from_data(const char *file_path, char *out, size_t out_len);
bool process_file_upload(cwist_db *db, form_field_t *f, int uid, int post_id, int media_quality_score, upload_result_t *out);

/* Upload MIME allow/deny policy (upload.settings, see config.h).
 * Returns true when a file with the given sniffed MIME type may be stored. */
bool upload_policy_check(const char *mime);
void get_file_timestamp_str(const char *file_path, char *out_ts, size_t max_len);

/* Truncate UTF-8 string at a valid character boundary (returns byte length <= max_bytes) */
size_t utf8_truncate_len(const char *str, size_t max_bytes);

/* Validate that path is under one of the allowed public prefixes and contains
 * no directory traversal.  Returns true only for safe, relative paths. */
bool is_safe_public_path(const char *path);

/* Validate a single filename / path segment: rejects empty, leading '.',
 * '/', '\\', "..", control chars (< 0x20 or 0x7f), and lengths > 255. */
bool is_safe_filename_segment(const char *name);

/* Verify via realpath() that candidate_path resolves strictly inside base_dir
 * (blocking traversal, symlinks escaping base_dir, and dangling symlinks). */
bool path_is_within_dir(const char *base_dir, const char *candidate_path);

/* Validate an uploaded filename: must be a safe single segment, carry an
 * explicit extension, and not use browser-script/executable extensions
 * (.html, .htm, .svg, .xml, .js, .php, .sh, .exe, etc.). */
bool upload_filename_allowed(const char *filename);

/* Return true if a MIME type can execute active script content in a browser
 * (e.g. text/html, application/xhtml+xml, image/svg+xml, javascript, xml). */
bool upload_mime_is_dangerous(const char *mime);

/* Copy filename into out with CR/LF, control chars, quotes, and slashes
 * stripped so it is safe to embed in a Content-Disposition header. */
void sanitize_content_disposition_filename(const char *filename, char *out, size_t out_len);

/* Sanitize a multipart filename to basename, removing any path components and
 * rejecting unsafe characters.  Returns a newly allocated string or NULL. */
char *sanitize_filename(const char *filename);
#endif
