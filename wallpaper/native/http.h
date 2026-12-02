/* HTTP(S) transfer with progress, SHA-256 while streaming, and a narrow
 * certificate policy for Apple's aerial CDN.
 *
 * sylvan.apple.com serves a certificate issued by Apple's own CA, which is not
 * in the public trust store (verified: issuer "Apple Server Authentication
 * CA"). The downloader accepts that chain only for *.apple.com and only after
 * checking that the issuer really is Apple, instead of turning verification
 * off globally.
 */
#ifndef HTTP_H
#define HTTP_H

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns 0 to abort the transfer. */
typedef int (*http_progress)(void *user, double received, double total);

/* 1 on success. sha256_hex receives 64 chars + NUL when asked. */
int http_download(const char *url, const char *destination,
                     http_progress progress, void *user,
                     volatile LONG *cancel, char *sha256_hex, double *bytes,
                     char *error, int error_cap);

/* Fetches a small resource (catalog manifest) into memory. */
int http_fetch(const char *url, char **out, int *out_size, char *error,
                  int error_cap);

/* Reads a body in place instead of staging it on disk first: the caller copies
 * the chunks into its own cache file, so a transfer needs room for itself once.
 * NULL on failure. */
void *http_stream_open(const char *url, char *error, int error_cap);

/* Opens a body starting at `offset`, resuming an interrupted transfer with a
 * byte range. The peer has to answer with a partial response; a full body is
 * refused so the caller never appends overlapping bytes. */
void *http_stream_open_at(const char *url, double offset, char *error,
                          int error_cap);

/* Content-Length, 0 when the server did not send one. */
double http_stream_total(void *stream);

/* Bytes read, 0 at the end of the body, -1 on failure. */
int http_stream_read(void *stream, void *buffer, int capacity, char *error,
                     int error_cap);

void http_stream_close(void *stream);

const char *http_last_cert_issuer(void);

/* The route the last successful transfer used: a forced proxy, the system
 * proxy, or a direct connection. */
const char *http_last_route(void);

#ifdef __cplusplus
}
#endif

#endif
