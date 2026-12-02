/* WinHTTP transfer: streams to disk, hashes on the fly, reports progress. */
#define _CRT_SECURE_NO_WARNINGS
#include "http.h"
#include "apple_ca.h"

#include <winhttp.h>
#include <wincrypt.h>

#include <glib.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "advapi32.lib")

static char g_cert_issuer[256];

const char *http_last_cert_issuer(void) { return g_cert_issuer; }

static char g_route[256] = {0};

const char *http_last_route(void) { return g_route; }

/* The browser's proxy, not WinHTTP's: a filtered network often reaches Apple's
 * CDN only that way, and WinHTTP's own configuration is normally empty. Reads
 * HKCU Internet Settings, picks the http(s) entry of "http=a;https=b" and drops
 * a scheme the caller may have written. */
static void system_proxy(wchar_t *server, int cap) {
  server[0] = 0;
  HKEY key;
  if (RegOpenKeyExW(
          HKEY_CURRENT_USER,
          L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings", 0,
          KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
    return;
  DWORD enabled = 0, type = 0, size = sizeof enabled;
  if (RegQueryValueExW(key, L"ProxyEnable", NULL, &type, (LPBYTE)&enabled,
                       &size) != ERROR_SUCCESS ||
      !enabled) {
    RegCloseKey(key);
    return;
  }
  wchar_t raw[512] = {0};
  type = 0;
  size = sizeof raw - sizeof(wchar_t);
  if (RegQueryValueExW(key, L"ProxyServer", NULL, &type, (LPBYTE)raw, &size) !=
          ERROR_SUCCESS ||
      type != REG_SZ) {
    RegCloseKey(key);
    return;
  }
  RegCloseKey(key);

  const wchar_t *value = raw;
  if (wcschr(raw, L'=')) {
    value = NULL;
    for (const wchar_t *entry = raw; entry && *entry;) {
      const wchar_t *equals = wcschr(entry, L'=');
      const wchar_t *end = wcschr(entry, L';');
      if (equals && (!end || equals < end)) {
        size_t name = (size_t)(equals - entry);
        if ((name == 4 && !_wcsnicmp(entry, L"http", 4)) ||
            (name == 5 && !_wcsnicmp(entry, L"https", 5))) {
          value = equals + 1;
          break;
        }
      }
      entry = end ? end + 1 : NULL;
    }
    if (!value) return;
  }
  size_t length = 0;
  while (value[length] && value[length] != L';' && length < (size_t)cap - 1)
    length++;
  memcpy(server, value, length * sizeof(wchar_t));
  server[length] = 0;
  if (!_wcsnicmp(server, L"http://", 7))
    memmove(server, server + 7,
            (wcslen(server + 7) + 1) * sizeof(wchar_t));
}

static int is_apple_host(const wchar_t *host) {
  size_t length = wcslen(host);
  if (length < 10) return 0;
  const wchar_t *tail = host + length;
  if (length >= 10 && !_wcsicmp(tail - 10, L".apple.com")) return 1;
  if (length == 10 && !_wcsicmp(host, L"apple.com")) return 1;
  return 0;
}

/* Verifies the peer certificate cryptographically against the pinned Apple
 * intermediate CA that issues *.apple.com aerial hosts.
 *
 * The earlier version ignored the unknown CA and then only looked for the
 * word "Apple" in the issuer's display name, so any self-signed certificate
 * claiming that name was accepted. Here the leaf's signature has to verify
 * under the pinned CA's public key, and both certificates have to be inside
 * their validity windows. Only *.apple.com hosts ever reach this check. */
static int remember_certificate(HINTERNET request) {
  PCCERT_CONTEXT leaf = NULL;
  DWORD size = sizeof leaf;
  if (!WinHttpQueryOption(request, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &leaf,
                          &size) ||
      !leaf)
    return 0;

  char issuer[256] = {0};
  CertGetNameStringA(leaf, CERT_NAME_SIMPLE_DISPLAY_TYPE,
                     CERT_NAME_ISSUER_FLAG, NULL, issuer, sizeof issuer);
  snprintf(g_cert_issuer, sizeof g_cert_issuer, "%s", issuer);

  PCCERT_CONTEXT ca = CertCreateCertificateContext(
      X509_ASN_ENCODING, kAppleServerCa, kAppleServerCaLength);
  int apple = 0;
  if (ca) {
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    if (CertVerifyTimeValidity(&now, leaf->pCertInfo) == 0 &&
        CertVerifyTimeValidity(&now, ca->pCertInfo) == 0 &&
        CryptVerifyCertificateSignature(0, X509_ASN_ENCODING,
                                        leaf->pbCertEncoded,
                                        leaf->cbCertEncoded,
                                        &ca->pCertInfo->SubjectPublicKeyInfo))
      apple = 1;
    CertFreeCertificateContext(ca);
  }
  CertFreeCertificateContext(leaf);
  return apple;
}

static void split_url(const wchar_t *url, wchar_t *host, int host_cap,
                      wchar_t *path, int path_cap, int *secure, int *port) {
  URL_COMPONENTS parts;
  memset(&parts, 0, sizeof parts);
  parts.dwStructSize = sizeof parts;
  parts.dwHostNameLength = (DWORD)-1;
  parts.dwUrlPathLength = (DWORD)-1;
  parts.dwExtraInfoLength = (DWORD)-1;
  *secure = 0;
  *port = 0;
  host[0] = 0;
  path[0] = 0;
  if (!WinHttpCrackUrl(url, 0, 0, &parts)) return;
  /* The component pointers are slices of the URL, not NUL-terminated at the
   * component boundary: copy exactly dwHostNameLength characters. */
  DWORD host_length = parts.dwHostNameLength < (DWORD)host_cap - 1
                          ? parts.dwHostNameLength
                          : (DWORD)host_cap - 1;
  memcpy(host, parts.lpszHostName, host_length * sizeof(wchar_t));
  host[host_length] = 0;
  if (parts.lpszUrlPath) {
    DWORD path_length = parts.dwUrlPathLength < (DWORD)path_cap - 1
                            ? parts.dwUrlPathLength
                            : (DWORD)path_cap - 1;
    memcpy(path, parts.lpszUrlPath, path_length * sizeof(wchar_t));
    path[path_length] = 0;
    if (parts.lpszExtraInfo && parts.dwExtraInfoLength) {
      DWORD used = path_length;
      DWORD extra = parts.dwExtraInfoLength < (DWORD)path_cap - used - 1
                        ? parts.dwExtraInfoLength
                        : (DWORD)path_cap - used - 1;
      memcpy(path + used, parts.lpszExtraInfo, extra * sizeof(wchar_t));
      path[used + extra] = 0;
    }
  }
  *secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
  *port = parts.nPort;
}



typedef struct {
  HINTERNET session;
  HINTERNET connection;
  HINTERNET request;
} http_handles;

static void close_handles(http_handles *h) {
  if (h->request) WinHttpCloseHandle(h->request);
  if (h->connection) WinHttpCloseHandle(h->connection);
  if (h->session) WinHttpCloseHandle(h->session);
  h->request = h->connection = h->session = NULL;
}

static int open_with_proxy(const wchar_t *url, const wchar_t *proxy,
                           double offset, int allow_apple_ca,
                           http_handles *out, char *error, int error_cap);

/* Appends one route's failure to the first one, so the caller sees every
 * attempt instead of just the last. */
static void append_failure(char *first, int cap, const char *error) {
  char combined[512];
  snprintf(combined, sizeof combined, "%s; %s", first, error ? error : "?");
  snprintf(first, cap, "%s", combined);
}

/* Tries the routes in order and keeps the reason of each failure, so a blocked
 * network names every attempt instead of one opaque error.
 *
 * `APPLE_WALLPAPER_PROXY` forces the route: an http://host:port value is used
 * as given, and "direct" skips every proxy. Otherwise a direct connection is
 * tried first and the browser's proxy second. A proxy that accepts the tunnel
 * and then stalls used to hold every clip for a full receive timeout before
 * the fast route was even attempted; on the reference network that meant no
 * aerial ever finished downloading. A filtered network still falls back to
 * the proxy when the direct route fails. */
static int open_request(const wchar_t *url, double offset, int allow_apple_ca,
                        http_handles *out, char *error, int error_cap) {
  wchar_t forced[512] = {0};
  const char *route = getenv("APPLE_WALLPAPER_PROXY");
  if (route && *route) {
    size_t length = strlen(route);
    if (length >= 512) length = 511;
    for (size_t i = 0; i < length; i++) forced[i] = (unsigned char)route[i];
    forced[length] = 0;
  }
  wchar_t system[512] = {0};
  system_proxy(system, 512);
  int direct_only = route && *route && !_wcsicmp(forced, L"direct");

  char first[512] = {0};
  int have_first = 0;
  if (!direct_only && forced[0]) {
    if (open_with_proxy(url, forced, offset, allow_apple_ca, out, error,
                        error_cap)) {
      snprintf(g_route, sizeof g_route, "forced %ls", forced);
      return 1;
    }
    snprintf(first, sizeof first, "%s", error);
    have_first = 1;
  }
  if (open_with_proxy(url, NULL, offset, allow_apple_ca, out, error,
                      error_cap)) {
    snprintf(g_route, sizeof g_route, "direct");
    return 1;
  }
  if (!have_first) {
    snprintf(first, sizeof first, "%s", error);
  } else {
    append_failure(first, sizeof first, error);
  }
  if (!direct_only && system[0]) {
    if (open_with_proxy(url, system, offset, allow_apple_ca, out, error,
                        error_cap)) {
      snprintf(g_route, sizeof g_route, "system %ls", system);
      return 1;
    }
    append_failure(first, sizeof first, error);
  }
  snprintf(error, error_cap, "%s", first);
  return 0;
}


/* Opens one request over one route: a named proxy when `proxy` is set, and a
 * direct connection otherwise. A positive `offset` resumes an interrupted
 * transfer with a byte range instead of starting the clip over. */
static int open_with_proxy(const wchar_t *url, const wchar_t *proxy,
                           double offset, int allow_apple_ca,
                           http_handles *out, char *error, int error_cap) {
  wchar_t host[256], path[1024];
  int secure = 0, port = 0;
  split_url(url, host, 256, path, 1024, &secure, &port);
  if (!host[0]) {
    snprintf(error, error_cap, "invalid URL");
    return 0;
  }
  memset(out, 0, sizeof *out);
  int named = proxy && proxy[0] != 0;
  out->session = WinHttpOpen(L"wallpaper-engine/0.2",
                             named ? WINHTTP_ACCESS_TYPE_NAMED_PROXY
                                   : WINHTTP_ACCESS_TYPE_NO_PROXY,
                             named ? proxy : WINHTTP_NO_PROXY_NAME,
                             WINHTTP_NO_PROXY_BYPASS, 0);
  if (!out->session) {
    snprintf(error, error_cap, "WinHttpOpen failed (%lu)", GetLastError());
    return 0;
  }
  /* The CDN can pause for a while between reads on a busy link; a short
   * receive timeout used to abort a clip that was still making progress. The
   * caller also watches for real stalls and resumes from the last byte. */
  WinHttpSetTimeouts(out->session, 10000, 10000, 30000, 120000);
  out->connection = WinHttpConnect(out->session, host, (INTERNET_PORT)port, 0);
  if (!out->connection) {
    snprintf(error, error_cap, "WinHttpConnect failed (%lu)", GetLastError());
    close_handles(out);
    return 0;
  }
  DWORD flags = secure ? WINHTTP_FLAG_SECURE : 0;
  out->request = WinHttpOpenRequest(out->connection, L"GET", path, NULL,
                                    WINHTTP_NO_REFERER,
                                    WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
  if (!out->request) {
    snprintf(error, error_cap, "WinHttpOpenRequest failed (%lu)", GetLastError());
    close_handles(out);
    return 0;
  }
  /* A redirect is surfaced instead of followed: WinHTTP would otherwise move
   * to a host that was never checked against Apple's pinned CA, and the caller
   * would see an opaque protocol error instead of the response. */
  DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
  WinHttpSetOption(out->request, WINHTTP_OPTION_REDIRECT_POLICY, &redirect,
                   sizeof redirect);
  if (allow_apple_ca && secure && is_apple_host(host)) {
    DWORD security = SECURITY_FLAG_IGNORE_UNKNOWN_CA;
    WinHttpSetOption(out->request, WINHTTP_OPTION_SECURITY_FLAGS, &security,
                     sizeof security);
  }
  wchar_t range[64] = {0};
  if (offset > 0.0) swprintf(range, 64, L"Range: bytes=%.0f-", offset);
  if (!WinHttpSendRequest(out->request,
                          offset > 0.0 ? (LPCWSTR)range
                                       : WINHTTP_NO_ADDITIONAL_HEADERS,
                          offset > 0.0 ? (DWORD)-1L : 0, WINHTTP_NO_REQUEST_DATA,
                          0, 0, 0)) {
    snprintf(error, error_cap, "request failed (%lu)", GetLastError());
    close_handles(out);
    return 0;
  }
  if (!WinHttpReceiveResponse(out->request, NULL)) {
    snprintf(error, error_cap, "response failed (%lu)", GetLastError());
    close_handles(out);
    return 0;
  }
  DWORD status = 0, size = sizeof status;
  WinHttpQueryHeaders(out->request,
                      WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                      WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                      WINHTTP_NO_HEADER_INDEX);
  if (offset > 0.0 && status == 200) {
    /* The server sent the whole body instead of the requested tail; appending
     * it to the bytes already held would corrupt the clip. */
    snprintf(error, error_cap, "server ignored the byte range");
    close_handles(out);
    return 0;
  }
  if (status != 200 && status != 206) {
    wchar_t location[1024] = {0};
    DWORD location_size = sizeof location - sizeof(wchar_t);
    if (status >= 300 && status < 400 &&
        WinHttpQueryHeaders(out->request, WINHTTP_QUERY_LOCATION,
                            WINHTTP_HEADER_NAME_BY_INDEX, location,
                            &location_size, WINHTTP_NO_HEADER_INDEX))
      snprintf(error, error_cap, "HTTP %lu redirect to %ls",
               (unsigned long)status, location);
    else
      snprintf(error, error_cap, "HTTP %lu", (unsigned long)status);
    close_handles(out);
    return 0;
  }
  if (allow_apple_ca && secure && is_apple_host(host) &&
      !remember_certificate(out->request)) {
    snprintf(error, error_cap,
             "certificate chain does not verify against Apple's CA (%s)",
             g_cert_issuer);
    close_handles(out);
    return 0;
  }
  return 1;
}

static double content_length(HINTERNET request) {
  wchar_t text[64];
  DWORD size = sizeof text;
  if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH,
                           WINHTTP_HEADER_NAME_BY_INDEX, text, &size,
                           WINHTTP_NO_HEADER_INDEX))
    return 0.0;
  return _wtof(text);
}

int http_download(const char *url, const char *destination,
                     http_progress progress, void *user,
                     volatile LONG *cancel, char *sha256_hex, double *bytes,
                     char *error, int error_cap) {
  if (error && error_cap) error[0] = '\0';
  if (bytes) *bytes = 0.0;
  if (sha256_hex) sha256_hex[0] = '\0';

  wchar_t wide[2048];
  MultiByteToWideChar(CP_UTF8, 0, url, -1, wide, 2048);

  http_handles handles;
  /* First attempt: normal verification. Apple's chain is private, so a
   * secure failure is retried with the CA pin below. */
  if (!open_request(wide, 0.0, 0, &handles, error, error_cap)) {
    char first[512];
    snprintf(first, sizeof first, "%s", error ? error : "request failed");
    if (!open_request(wide, 0.0, 1, &handles, error, error_cap)) {
      snprintf(error, error_cap, "%s; retry: %s", first,
               error ? error : "?" );
      return 0;
    }
  }

  FILE *file = fopen(destination, "wb");
  if (!file) {
    snprintf(error, error_cap, "cannot write %s", destination);
    close_handles(&handles);
    return 0;
  }
  GChecksum *checksum = g_checksum_new(G_CHECKSUM_SHA256);
  double total = content_length(handles.request);
  double received = 0.0;
  unsigned char buffer[65536];
  int ok = 1;
  ULONGLONG last_report = 0;
  for (;;) {
    if (cancel && *cancel) {
      snprintf(error, error_cap, "cancelled");
      ok = 0;
      break;
    }
    DWORD read = 0;
    if (!WinHttpReadData(handles.request, buffer, sizeof buffer, &read)) {
      snprintf(error, error_cap, "read failed (%lu)", GetLastError());
      ok = 0;
      break;
    }
    if (read == 0) break;
    if (fwrite(buffer, 1, read, file) != read) {
      snprintf(error, error_cap, "short write");
      ok = 0;
      break;
    }
    g_checksum_update(checksum, buffer, read);
    received += read;
    ULONGLONG now = GetTickCount64();
    if (progress && now - last_report > 150) {
      last_report = now;
      if (!progress(user, received, total)) {
        snprintf(error, error_cap, "cancelled by caller");
        ok = 0;
        break;
      }
    }
  }
  fclose(file);
  close_handles(&handles);

  if (ok && total > 0.0 && received + 0.5 < total) {
    snprintf(error, error_cap, "truncated: %.0f of %.0f bytes", received, total);
    ok = 0;
  }
  if (!ok) {
    remove(destination);
    if (checksum) g_checksum_free(checksum);
    return 0;
  }
  if (bytes) *bytes = received;
  if (error && error_cap) error[0] = '\0';
  if (sha256_hex) {
    const char *digest = g_checksum_get_string(checksum);
    snprintf(sha256_hex, 65, "%s", digest ? digest : "");
  }
  if (checksum) g_checksum_free(checksum);
  if (progress) progress(user, received, total > 0 ? total : received);
  return 1;
}

/* A body read straight from the socket. The cache writes the chunks as they
 * arrive, so the transfer does not need a second file of the same size. */
typedef struct {
  http_handles handles;
  double total;
} http_stream;

/* Full body size of a partial response, from "Content-Range: bytes a-b/total".
 * Content-Length alone would only describe the remaining slice of a resumed
 * transfer, and the caller needs the size of the whole clip. */
static double content_range_total(HINTERNET request) {
  wchar_t text[128];
  DWORD size = sizeof text;
  if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_CUSTOM, L"Content-Range",
                           text, &size, WINHTTP_NO_HEADER_INDEX))
    return -1.0;
  const wchar_t *slash = wcsrchr(text, L'/');
  if (!slash) return -1.0;
  double total = _wtof(slash + 1);
  return total > 0.0 ? total : -1.0;
}

static void *stream_open_at(const char *url, double offset, char *error,
                            int error_cap) {
  if (error && error_cap) error[0] = '\0';
  wchar_t wide[2048];
  MultiByteToWideChar(CP_UTF8, 0, url, -1, wide, 2048);
  http_stream *stream = calloc(1, sizeof *stream);
  if (!stream) {
    snprintf(error, error_cap, "out of memory");
    return NULL;
  }
  /* Verify Apple hosts against the pinned issuer on each route immediately;
   * trying direct first after a proxy CA failure can consume the whole timeout. */
  if (!open_request(wide, offset, 1, &stream->handles, error, error_cap)) {
    free(stream);
    return NULL;
  }
  stream->total = content_length(stream->handles.request);
  if (offset > 0.0) {
    double full = content_range_total(stream->handles.request);
    if (full > 0.0) stream->total = full;
  }
  return stream;
}

void *http_stream_open(const char *url, char *error, int error_cap) {
  return stream_open_at(url, 0.0, error, error_cap);
}

void *http_stream_open_at(const char *url, double offset, char *error,
                          int error_cap) {
  return stream_open_at(url, offset, error, error_cap);
}

double http_stream_total(void *handle) {
  http_stream *stream = handle;
  return stream ? stream->total : 0.0;
}

int http_stream_read(void *handle, void *buffer, int capacity, char *error,
                     int error_cap) {
  http_stream *stream = handle;
  if (!stream) return -1;
  DWORD read = 0;
  if (!WinHttpReadData(stream->handles.request, buffer, (DWORD)capacity, &read)) {
    snprintf(error, error_cap, "read failed (%lu)", GetLastError());
    return -1;
  }
  return (int)read;
}

void http_stream_close(void *handle) {
  http_stream *stream = handle;
  if (!stream) return;
  close_handles(&stream->handles);
  free(stream);
}

int http_fetch(const char *url, char **out, int *out_size, char *error,
                  int error_cap) {
  if (out) *out = NULL;
  if (out_size) *out_size = 0;
  wchar_t wide[2048];
  MultiByteToWideChar(CP_UTF8, 0, url, -1, wide, 2048);
  http_handles handles;
  if (!open_request(wide, 0.0, 0, &handles, error, error_cap)) {
    char first[512];
    snprintf(first, sizeof first, "%s", error ? error : "request failed");
    if (!open_request(wide, 0.0, 1, &handles, error, error_cap)) {
      snprintf(error, error_cap, "%s; retry: %s", first, error ? error : "?");
      return 0;
    }
  }
  GString *text = g_string_new(NULL);
  unsigned char buffer[65536];
  int ok = 1;
  for (;;) {
    DWORD read = 0;
    if (!WinHttpReadData(handles.request, buffer, sizeof buffer, &read)) {
      snprintf(error, error_cap, "read failed (%lu)", GetLastError());
      ok = 0;
      break;
    }
    if (read == 0) break;
    g_string_append_len(text, (const char *)buffer, read);
    if (text->len > 64 * 1024 * 1024) {
      snprintf(error, error_cap, "response too large");
      ok = 0;
      break;
    }
  }
  close_handles(&handles);
  if (!ok) {
    g_string_free(text, TRUE);
    return 0;
  }
  if (out_size) *out_size = (int)text->len;
  if (out) *out = g_string_free(text, FALSE);
  else g_string_free(text, TRUE);
  return 1;
}
