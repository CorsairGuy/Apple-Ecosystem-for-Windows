//! Temporary check: one Apple clip through the verified client and the cache.
//!
//! Run it twice with the same cache folder: the first run downloads, the second
//! one must answer `route=disk cache` without a network request.

use std::io::{Read, Write};
use std::net::TcpStream;
use std::time::{Duration, Instant};

fn loopback_body(local: &str) -> std::io::Result<u64> {
    let rest = local.strip_prefix("http://").unwrap_or(local);
    let (host, path) = rest.split_once('/').unwrap_or((rest, ""));
    let mut stream = TcpStream::connect(host)?;
    write!(stream, "GET /{path} HTTP/1.1\r\nHost: {host}\r\nConnection: close\r\n\r\n")?;
    let mut data = Vec::new();
    stream.read_to_end(&mut data)?;
    let head_end = data
        .windows(4)
        .position(|window| window == b"\r\n\r\n")
        .map(|at| at + 4)
        .unwrap_or(0);
    let head = String::from_utf8_lossy(&data[..head_end]).to_string();
    let length = head
        .lines()
        .find_map(|line| {
            line.to_ascii_lowercase()
                .strip_prefix("content-length:")
                .map(|value| value.trim().parse::<u64>().unwrap_or(0))
        })
        .unwrap_or(0);
    Ok(if length > 0 {
        length
    } else {
        data.len().saturating_sub(head_end) as u64
    })
}

fn main() {
    // `--fetch URL` checks a small resource: the public roots and the
    // certificate check, without a multi-hundred-megabyte clip.
    if std::env::args().nth(1).as_deref() == Some("--fetch") {
        let url = std::env::args().nth(2).expect("url");
        match wallpaper::net::fetch(&url, 8 * 1024 * 1024) {
            Ok(body) => println!("FETCH OK {url}: {} bytes", body.len()),
            Err(error) => {
                println!("FETCH FAILED {url}: {error}");
                std::process::exit(1);
            }
        }
        return;
    }
    let url = std::env::args().nth(1).expect("clip url");
    let dir = std::env::args()
        .nth(2)
        .map(std::path::PathBuf::from)
        .unwrap_or_else(|| std::env::temp_dir().join("apple-cdn-check"));
    wallpaper::memory::configure(&dir, 4096.0);
    let started = Instant::now();
    let local = wallpaper::memory::local_url(&url);
    loop {
        match wallpaper::memory::state(&url) {
            wallpaper::memory::Load::Ready => break,
            wallpaper::memory::Load::Failed => {
                println!(
                    "FAILED after {:.1} s: {}",
                    started.elapsed().as_secs_f64(),
                    wallpaper::memory::failure(&url).unwrap_or_default()
                );
                std::process::exit(1);
            }
            wallpaper::memory::Load::Downloading => {
                if started.elapsed() > Duration::from_secs(600) {
                    println!("TIMEOUT");
                    std::process::exit(1);
                }
                std::thread::sleep(Duration::from_millis(500));
            }
        }
    }
    let bytes = loopback_body(&local).unwrap_or(0);
    println!(
        "OK {bytes} bytes in {:.1} s, route={}",
        started.elapsed().as_secs_f64(),
        wallpaper::memory::route(&url)
    );
}
