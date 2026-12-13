//! Clips are downloaded into memory and handed to the decoder from a loopback
//! endpoint: nothing of a clip's size reaches the drive, and the picture starts
//! only when the whole clip is in memory, so playback reads at memory speed
//! instead of the network's. The next clip downloads while the current plays.

use std::collections::{HashMap, VecDeque};
use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Condvar, Mutex, OnceLock};

use crate::devices;

/// How many clips stay in memory: the one on screen, the one a cross-fade is
/// bringing in and the one being fetched for later. Dropping the playing clip
/// early would answer its remaining range requests with 404.
const KEEP: usize = 3;

struct Clip {
    /// Shared with every connection that hands the clip to a decoder: a
    /// multi-hundred-megabyte clip is never copied per request.
    body: Mutex<Option<Arc<Vec<u8>>>>,
    finished: Mutex<(bool, Option<String>)>,
    ready: Condvar,
    last_progress: Mutex<std::time::Instant>,
    /// 1 when the body came from the drive rather than from the CDN.
    from_disk: AtomicBool,
}

/// A transfer that has produced nothing for this long is given up on. A CDN
/// reached through a proxy that accepts the tunnel and then says nothing would
/// otherwise leave the wallpaper waiting forever.
const TRANSFER_TIMEOUT: std::time::Duration = std::time::Duration::from_secs(180);

/// The clip cache on the drive: a clip is downloaded once, and every later
/// start reads it from here instead of asking the CDN again.
struct Cache {
    /// Its own folder, so the size cleanup never touches another cache.
    dir: PathBuf,
    limit: u64,
}

static CACHE: OnceLock<Option<Cache>> = OnceLock::new();

/// Sets the cache folder and its size limit. Called once, when the host starts.
/// A negative or zero limit keeps the default of 4 GB.
pub fn configure(dir: &Path, limit_mb: f64) {
    let _ = CACHE.set(if dir.as_os_str().is_empty() {
        None
    } else {
        let dir = dir.join("clips");
        let _ = std::fs::create_dir_all(&dir);
        let limit = if limit_mb > 0.0 {
            (limit_mb * 1024.0 * 1024.0) as u64
        } else {
            4096 * 1024 * 1024
        };
        Some(Cache { dir, limit })
    });
}

fn cache() -> Option<&'static Cache> {
    CACHE.get().and_then(|cache| cache.as_ref())
}

impl Cache {
    fn path(&self, key: &str) -> PathBuf {
        self.dir.join(format!("{key}.clip"))
    }

    /// Writes the clip through a temporary file, then drops the oldest files
    /// until the folder fits inside its limit again.
    fn store(&self, key: &str, bytes: &[u8]) {
        let path = self.path(key);
        if crate::net::write_atomic(&path, bytes).is_err() {
            let _ = std::fs::remove_file(path.with_extension("part"));
            return;
        }
        self.prune();
    }

    fn prune(&self) {
        let Ok(entries) = std::fs::read_dir(&self.dir) else {
            return;
        };
        let mut files = Vec::new();
        let mut total = 0u64;
        for entry in entries.flatten() {
            let Ok(meta) = entry.metadata() else { continue };
            if !meta.is_file() {
                continue;
            }
            total += meta.len();
            files.push((meta.modified().ok(), meta.len(), entry.path()));
        }
        if total <= self.limit {
            return;
        }
        // Oldest first. The clip just written is the newest, so it stays.
        files.sort_by_key(|(when, _, _)| *when);
        for (_, size, path) in files {
            if total <= self.limit {
                break;
            }
            if std::fs::remove_file(&path).is_ok() {
                total = total.saturating_sub(size);
            }
        }
    }
}

impl Clip {
    fn new() -> Clip {
        Clip {
            body: Mutex::new(None),
            finished: Mutex::new((false, None)),
            ready: Condvar::new(),
            last_progress: Mutex::new(std::time::Instant::now()),
            from_disk: AtomicBool::new(false),
        }
    }

    /// Bytes of a finished clip; blocks while the download is still running.
    fn wait(&self) -> Option<Arc<Vec<u8>>> {
        let mut finished = self.finished.lock().expect("clip lock");
        while !finished.0 {
            let (guard, _) = self
                .ready
                .wait_timeout(finished, std::time::Duration::from_secs(600))
                .expect("clip wait");
            finished = guard;
            if !finished.0 {
                return None;
            }
        }
        if finished.1.is_some() {
            return None;
        }
        drop(finished);
        self.body.lock().expect("clip body").clone()
    }
}

struct Store {
    clips: HashMap<String, Arc<Clip>>,
    order: VecDeque<String>,
}

fn store() -> &'static Mutex<Store> {
    static STORE: OnceLock<Mutex<Store>> = OnceLock::new();
    STORE.get_or_init(|| {
        Mutex::new(Store {
            clips: HashMap::new(),
            order: VecDeque::new(),
        })
    })
}

fn key_for(url: &str) -> String {
    // FNV-1a: stable across runs, short enough for a path.
    let mut hash: u64 = 0xcbf2_9ce4_8422_2325;
    for byte in url.as_bytes() {
        hash ^= *byte as u64;
        hash = hash.wrapping_mul(0x1000_0000_01b3);
    }
    format!("{hash:016x}")
}

/// Starts a download unless the clip is already held, and returns the loopback
/// URL the decoder should open.
pub fn local_url(url: &str) -> String {
    let key = key_for(url);
    let mut state = store().lock().expect("store lock");
    if !state.clips.contains_key(&key) {
        let clip = Arc::new(Clip::new());
        state.clips.insert(key.clone(), Arc::clone(&clip));
        state.order.push_back(key.clone());
        while state.order.len() > KEEP {
            if let Some(oldest) = state.order.pop_front() {
                state.clips.remove(&oldest);
            }
        }
        let source = url.to_string();
        let cache_key = key.clone();
        std::thread::Builder::new()
            .name("clip-memory".to_string())
            .spawn(move || download(clip, source, cache_key))
            .expect("clip thread");
    } else if let Some(position) = state.order.iter().position(|entry| entry == &key) {
        // Keep recently used clips at the back.
        state.order.remove(position);
        state.order.push_back(key.clone());
    }
    drop(state);
    format!("http://127.0.0.1:{}/{key}", port())
}

/// Whether a path is a catalog address rather than a local file.
pub fn is_remote(path: &std::path::Path) -> bool {
    let text = path.to_string_lossy();
    text.starts_with("http://") || text.starts_with("https://")
}

/// How far a requested clip's download has come.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Load {
    Downloading,
    Ready,
    Failed,
}

/// The state of a clip that is being kept in memory.
pub fn state(url: &str) -> Load {
    let key = key_for(url);
    let state = store().lock().expect("store lock");
    let Some(clip) = state.clips.get(&key) else {
        return Load::Downloading;
    };
    let mut finished = clip.finished.lock().expect("clip lock");
    if !finished.0 {
        if clip.last_progress.lock().expect("progress lock").elapsed() > TRANSFER_TIMEOUT {
            *finished = (
                true,
                Some(format!(
                    "no bytes in {} s; the proxy or the CDN never answered",
                    TRANSFER_TIMEOUT.as_secs()
                )),
            );
            clip.ready.notify_all();
            return Load::Failed;
        }
        return Load::Downloading;
    }
    if finished.1.is_some() {
        Load::Failed
    } else {
        Load::Ready
    }
}

/// The loopback URL for a catalog address, or the path itself for a local file.
pub fn locate(path: &std::path::Path) -> std::path::PathBuf {
    let text = path.to_string_lossy();
    if is_remote(path) {
        std::path::PathBuf::from(local_url(&text))
    } else {
        path.to_path_buf()
    }
}

/// Why the last attempt at a clip failed, if it did.
pub fn failure(url: &str) -> Option<String> {
    let key = key_for(url);
    let state = store().lock().expect("store lock");
    let clip = state.clips.get(&key)?;
    let finished = clip.finished.lock().expect("clip lock");
    finished.1.clone()
}

/// Allow the engine's next retry to create a fresh transfer.
pub fn forget_failed(url: &str) {
    let key = key_for(url);
    let mut state = store().lock().expect("store lock");
    let failed = state.clips.get(&key).is_some_and(|clip| {
        let finished = clip.finished.lock().expect("clip lock");
        finished.0 && finished.1.is_some()
    });
    if failed {
        state.clips.remove(&key);
        state.order.retain(|entry| entry != &key);
    }
}

/// Downloads a clip that is expected to play later.
pub fn prefetch(url: &str) {
    if url.starts_with("http://") || url.starts_with("https://") {
        let _ = local_url(url);
    }
}

/// How many times a dropped transfer is resumed before the clip is given up.
/// The CDN and a proxy both drop long reads; restarting a multi-hundred-
/// megabyte clip from zero on every drop meant nothing ever finished on the
/// reference network.
const TRANSFER_ATTEMPTS: usize = 8;

fn download(clip: Arc<Clip>, url: String, key: String) {
    // The drive comes first: a clip downloaded before is read from the cache,
    // so the second start needs no network at all.
    if let Some(cache) = cache() {
        let path = cache.path(&key);
        match std::fs::read(&path) {
            Ok(bytes) if !bytes.is_empty() => {
                clip.from_disk.store(true, Ordering::Relaxed);
                finish(clip, Ok(bytes));
                return;
            }
            Ok(_) => {
                // An empty file is a broken cache entry, not a clip.
                let _ = std::fs::remove_file(&path);
            }
            Err(_) => {}
        }
    }
    let mut body = Vec::new();
    let result = (|| -> Result<(), String> {
        // The address is used exactly as the catalog gave it. Rewriting an
        // Apple https clip to http used to hand the decoder whatever a proxy
        // answered for the plain-text URL (a 503 with an empty body), which
        // opened as "not a video". TLS is verified by rustls against the
        // public roots plus the bundled Apple Root CA; see net.rs.
        let mut expected = 0.0f64;
        let mut attempt = 0usize;
        let mut last_error = String::new();
        loop {
            let offset = body.len() as f64;
            let stream = match devices::Stream::open_at(&url, offset) {
                Ok(stream) => stream,
                Err(error) => {
                    last_error = error.clone();
                    if error.contains("ignored the byte range") {
                        // The peer sent the whole body; the bytes already held
                        // would overlap it, so this attempt starts over.
                        body.clear();
                        expected = 0.0;
                    }
                    attempt += 1;
                    if attempt >= TRANSFER_ATTEMPTS {
                        return Err(format!("{last_error} (после {attempt} попыток)"));
                    }
                    std::thread::sleep(std::time::Duration::from_secs(2));
                    continue;
                }
            };
            let total = stream.total();
            if total > 0.0 {
                expected = expected.max(total);
            }
            let mut buffer = vec![0u8; 1 << 20];
            let mut failed = None;
            loop {
                match stream.read(&mut buffer) {
                    Ok(0) => break,
                    Ok(read) => {
                        body.extend_from_slice(&buffer[..read]);
                        *clip.last_progress.lock().expect("progress lock") =
                            std::time::Instant::now();
                    }
                    Err(error) => {
                        failed = Some(error);
                        break;
                    }
                }
            }
            drop(stream);
            if expected > 0.0 && body.len() as f64 >= expected {
                break;
            }
            if let Some(error) = &failed {
                last_error = error.clone();
            }
            if expected == 0.0 && failed.is_none() {
                // No length announced and the body ended cleanly: done.
                break;
            }
            attempt += 1;
            if attempt >= TRANSFER_ATTEMPTS {
                if failed.is_some() {
                    return Err(format!("{last_error} (после {attempt} попыток)"));
                }
                return Err(format!(
                    "truncated: {} of {expected:.0} bytes",
                    body.len()
                ));
            }
            // A second of pause lets a reset tunnel recover before the range
            // request asks for the rest.
            std::thread::sleep(std::time::Duration::from_secs(2));
        }
        // An empty or short body used to count as a finished download: the
        // loopback then served a few zero bytes and GStreamer reported "can't
        // typefind stream", which read as "the CDN is not a video". A body
        // that does not match the announced length is a failed transfer.
        if body.is_empty() {
            return Err(format!(
                "empty body (content-length {expected:.0}); the proxy answered without the clip"
            ));
        }
        if expected > 0.0 && (body.len() as f64) < expected {
            return Err(format!(
                "truncated: {} of {expected:.0} bytes",
                body.len()
            ));
        }
        Ok(())
    })();
    if result.is_ok() {
        if let Some(cache) = cache() {
            cache.store(&key, &body);
        }
    }
    finish(clip, result.map(|()| body));
}

/// Publishes the outcome of a transfer, unless a waiter already gave up on it.
fn finish(clip: Arc<Clip>, result: Result<Vec<u8>, String>) {
    let mut finished = clip.finished.lock().expect("clip lock");
    if finished.0 && finished.1.is_some() {
        // Already given up on by a waiter; late data must not turn it Ready.
        return;
    }
    match result {
        Ok(body) => {
            *clip.body.lock().expect("clip body") = Some(Arc::new(body));
            *finished = (true, None);
        }
        Err(error) => *finished = (true, Some(error)),
    }
    clip.ready.notify_all();
}

/// Where the body of `url` came from: the drive or the CDN.
pub fn route(url: &str) -> String {
    let key = key_for(url);
    let state = store().lock().expect("store lock");
    let from_disk = state
        .clips
        .get(&key)
        .is_some_and(|clip| clip.from_disk.load(Ordering::Relaxed));
    if from_disk {
        "disk cache".to_string()
    } else {
        "https".to_string()
    }
}

fn port() -> u16 {
    static PORT: OnceLock<u16> = OnceLock::new();
    *PORT.get_or_init(|| {
        let listener = TcpListener::bind(("127.0.0.1", 0)).expect("loopback listener");
        let port = listener.local_addr().expect("listener address").port();
        std::thread::Builder::new()
            .name("clip-server".to_string())
            .spawn(move || {
                for connection in listener.incoming().flatten() {
                    std::thread::spawn(move || serve(connection));
                }
            })
            .expect("clip server");
        port
    })
}

fn serve(mut connection: TcpStream) {
    let mut request = Vec::new();
    let mut byte = [0u8; 1];
    while request.len() < 8192 {
        match connection.read(&mut byte) {
            Ok(0) => break,
            Ok(_) => {
                request.push(byte[0]);
                if request.ends_with(b"\r\n\r\n") {
                    break;
                }
            }
            Err(_) => return,
        }
    }
    let text = String::from_utf8_lossy(&request);
    let mut lines = text.lines();
    let Some(first) = lines.next() else {
        return;
    };
    let path = first.split_whitespace().nth(1).unwrap_or("/");
    let key = path.trim_start_matches('/').split('?').next().unwrap_or("");
    let range = lines
        .find_map(|line| line.strip_prefix("Range: ").or_else(|| line.strip_prefix("range: ")))
        .and_then(parse_range);

    let clip = {
        let state = store().lock().expect("store lock");
        state.clips.get(key).cloned()
    };
    let Some(clip) = clip else {
        let _ = connection.write_all(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        return;
    };
    let Some(body) = clip.wait() else {
        let _ = connection.write_all(b"HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\n\r\n");
        return;
    };
    let total = body.len() as u64;
    let (start, end) = match range {
        Some((start, end)) => (start.min(total), end.unwrap_or(total - 1).min(total - 1)),
        None => (0, total.saturating_sub(1)),
    };
    if total == 0 || start > end {
        let _ = connection.write_all(b"HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\n\r\n");
        return;
    }
    let slice = &body[start as usize..=end as usize];
    let header = if range.is_some() {
        format!(
            "HTTP/1.1 206 Partial Content\r\nContent-Type: video/quicktime\r\nAccept-Ranges: bytes\r\nContent-Range: bytes {start}-{end}/{total}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
            slice.len()
        )
    } else {
        format!(
            "HTTP/1.1 200 OK\r\nContent-Type: video/quicktime\r\nAccept-Ranges: bytes\r\nContent-Length: {total}\r\nConnection: close\r\n\r\n"
        )
    };
    let _ = connection.write_all(header.as_bytes());
    let _ = connection.write_all(slice);
    let _ = connection.flush();
}

fn parse_range(value: &str) -> Option<(u64, Option<u64>)> {
    let value = value.trim();
    let value = value.strip_prefix("bytes=")?;
    let (start, end) = value.split_once('-')?;
    let start = start.trim().parse::<u64>().ok()?;
    let end = end.trim().parse::<u64>().ok();
    Some((start, end))
}
