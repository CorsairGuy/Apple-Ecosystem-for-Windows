//! HTTPS transfers to Apple's CDN with the real certificate chain checked.
//!
//! `sylvan.apple.com` sends a leaf certificate and one intermediate, but not the
//! `Apple Root CA` that signs that intermediate. The root is in neither the
//! public bundle nor this machine's Windows store, so every transfer ended in
//! "unable to get local issuer certificate" (WinHTTP 12175) while the file
//! itself was served fine.
//!
//! The root is bundled with the program (`wallpaper/assets/Apple-Root-CA.pem`,
//! source `https://www.apple.com/appleca/AppleIncRootCertificate.cer`) and put
//! next to the public roots. rustls verifies every connection against that
//! store: host name, chain, signatures and dates are all checked. No check is
//! switched off, and nothing is written to the Windows certificate store.
//!
//! The client is used for clip bodies and for catalogs and manifests, so no
//! Apple request goes through WinHTTP or Schannel any more.

use std::cell::RefCell;
use std::io::Read;
use std::sync::OnceLock;
use std::time::Duration;

use reqwest::blocking::{Client, Response};
use reqwest::header::{ACCEPT, RANGE};
use reqwest::{Certificate, Proxy, StatusCode};

/// Apple Root CA, PEM. See the module comment for its origin and subject.
const APPLE_ROOT_PEM: &[u8] = include_bytes!("../assets/Apple-Root-CA.pem");

/// How long one request may take from start to last byte. A clip is a few
/// hundred megabytes, so the limit is generous; it exists so a connection that
/// never finishes cannot hold a thread forever.
const REQUEST_LIMIT: Duration = Duration::from_secs(900);

/// How many times a small resource (a catalog or a manifest) is asked for
/// before the caller is told it failed.
const FETCH_ATTEMPTS: usize = 3;

/// Pause between two attempts. Apple's CDN resets a connection now and then;
/// a second of rest usually lets the next request through.
const RETRY_PAUSE: Duration = Duration::from_secs(2);

/// The one HTTPS client: public roots plus Apple's own root.
fn client() -> Result<&'static Client, String> {
    static CLIENT: OnceLock<Result<Client, String>> = OnceLock::new();
    CLIENT
        .get_or_init(build)
        .as_ref()
        .map_err(|error| error.clone())
}

fn build() -> Result<Client, String> {
    let root = Certificate::from_pem(APPLE_ROOT_PEM)
        .map_err(|error| format!("the bundled Apple root is not a certificate: {error}"))?;
    let mut builder = Client::builder()
        .use_rustls_tls()
        // The public roots stay in place; Apple's root is added to them, so a
        // normal https host verifies exactly as before.
        .tls_built_in_root_certs(true)
        .add_root_certificate(root)
        .connect_timeout(Duration::from_secs(20))
        .timeout(REQUEST_LIMIT)
        .redirect(reqwest::redirect::Policy::limited(5))
        .user_agent("apple-ecosystem/0.1");
    // APPLE_WALLPAPER_PROXY still decides the route: a proxy, or "direct".
    // Without it the client uses the system proxy settings, as WinHTTP did.
    match std::env::var("APPLE_WALLPAPER_PROXY") {
        Ok(value) if value.trim().eq_ignore_ascii_case("direct") => {
            builder = builder.no_proxy();
        }
        Ok(value) if !value.trim().is_empty() => {
            let proxy = Proxy::all(value.trim()).map_err(|error| {
                format!("APPLE_WALLPAPER_PROXY is not a proxy address: {error}")
            })?;
            builder = builder.proxy(proxy);
        }
        _ => {}
    }
    builder
        .build()
        .map_err(|error| format!("cannot build the HTTPS client: {error}"))
}

/// Every cause below the outermost message, so the log names what really
/// happened (a reset, a refused connection, a DNS failure) and not just
/// "error sending request".
fn chain(error: &(dyn std::error::Error + 'static)) -> String {
    let mut text = String::new();
    let mut source = error.source();
    while let Some(cause) = source {
        if !text.is_empty() {
            text.push_str(": ");
        }
        text.push_str(&cause.to_string());
        source = cause.source();
    }
    text
}

/// A failure in words that name the cause a person can act on.
fn explain(error: &reqwest::Error, url: &str) -> String {
    let causes = chain(error);
    let text = if causes.is_empty() {
        format!("{error}")
    } else {
        format!("{error}: {causes}")
    };
    let lower = text.to_lowercase();
    if lower.contains("certificate") || lower.contains("tls") || lower.contains("handshake") {
        format!("the TLS check did not pass ({url}): {text}")
    } else if lower.contains("reset") || lower.contains("connection closed") {
        format!("the CDN reset the connection ({url}): {text}")
    } else if error.is_timeout() {
        format!("the transfer timed out after {} s ({url})", REQUEST_LIMIT.as_secs())
    } else if error.is_connect() {
        format!("cannot reach the CDN ({url}): {text}")
    } else {
        format!("{url}: {text}")
    }
}

fn explain_read(error: &std::io::Error, url: &str) -> String {
    let text = error.to_string();
    if text.to_lowercase().contains("reset") {
        format!("the CDN reset the connection while reading ({url}): {text}")
    } else {
        format!("read from the CDN failed ({url}): {text}")
    }
}

/// Full size of the body from `Content-Range: bytes a-b/total`.
fn range_total(response: &Response) -> Option<f64> {
    let text = response
        .headers()
        .get("content-range")?
        .to_str()
        .ok()?;
    let total = text.rsplit('/').next()?.trim().parse::<f64>().ok()?;
    (total > 0.0).then_some(total)
}

/// A clip body read from the CDN. `read` returns the bytes that arrived; the
/// caller owns the loop, the retries and the cache file.
pub struct Body {
    response: RefCell<Response>,
    total: f64,
    url: String,
}

impl Body {
    /// Opens `url`, continuing at `offset` bytes when it is above zero.
    pub fn open(url: &str, offset: f64) -> Result<Body, String> {
        let client = client()?;
        let mut request = client.get(url).header(ACCEPT, "*/*");
        if offset > 0.0 {
            request = request.header(RANGE, format!("bytes={}-", offset as u64));
        }
        let response = request.send().map_err(|error| explain(&error, url))?;
        let status = response.status();
        if offset > 0.0 && status == StatusCode::OK {
            // The peer sent the whole body; appending it to the bytes already
            // held would corrupt the clip.
            return Err("the server ignored the byte range".to_string());
        }
        if !status.is_success() {
            return Err(format!("the CDN answered HTTP {} ({url})", status.as_u16()));
        }
        let total = if offset > 0.0 {
            range_total(&response)
                .or_else(|| response.content_length().map(|length| length as f64))
                .unwrap_or(0.0)
        } else {
            response.content_length().map(|length| length as f64).unwrap_or(0.0)
        };
        Ok(Body {
            response: RefCell::new(response),
            total,
            url: url.to_string(),
        })
    }

    /// Size of the whole body, 0 when the CDN did not announce it.
    pub fn total(&self) -> f64 {
        self.total
    }

    pub fn read(&self, buffer: &mut [u8]) -> Result<usize, String> {
        let mut response = self.response.borrow_mut();
        response
            .read(buffer)
            .map_err(|error| explain_read(&error, &self.url))
    }
}

/// Fetches a small resource (catalog, manifest) into memory, with a few
/// attempts so one reset does not end the run.
pub fn fetch(url: &str, limit: usize) -> Result<Vec<u8>, String> {
    let mut last = String::new();
    for attempt in 1..=FETCH_ATTEMPTS {
        match fetch_once(url, limit) {
            Ok(body) => return Ok(body),
            Err(error) => {
                last = if attempt < FETCH_ATTEMPTS {
                    format!("{error} (attempt {attempt} of {FETCH_ATTEMPTS})")
                } else {
                    format!("{error} (after {FETCH_ATTEMPTS} attempts)")
                };
                if attempt < FETCH_ATTEMPTS {
                    std::thread::sleep(RETRY_PAUSE);
                }
            }
        }
    }
    Err(last)
}

fn fetch_once(url: &str, limit: usize) -> Result<Vec<u8>, String> {
    let client = client()?;
    let response = client
        .get(url)
        .send()
        .map_err(|error| explain(&error, url))?;
    let status = response.status();
    if !status.is_success() {
        return Err(format!("the server answered HTTP {} ({url})", status.as_u16()));
    }
    if let Some(length) = response.content_length() {
        if length as usize > limit {
            return Err(format!("the body is larger than {limit} bytes ({url})"));
        }
    }
    let mut body = Vec::new();
    let mut reader = response.take(limit as u64 + 1);
    reader
        .read_to_end(&mut body)
        .map_err(|error| explain_read(&error, url))?;
    if body.len() > limit {
        return Err(format!("the body is larger than {limit} bytes ({url})"));
    }
    Ok(body)
}

/// Writes `bytes` to `path` through a temporary file, so a half-written file is
/// never taken for a good one.
pub fn write_atomic(path: &std::path::Path, bytes: &[u8]) -> Result<(), String> {
    let temp = path.with_extension("part");
    if let Some(parent) = path.parent() {
        std::fs::create_dir_all(parent).map_err(|error| error.to_string())?;
    }
    std::fs::write(&temp, bytes).map_err(|error| error.to_string())?;
    std::fs::rename(&temp, path).map_err(|error| {
        let _ = std::fs::remove_file(&temp);
        error.to_string()
    })
}
