fn main() -> Result<(), Box<dyn std::error::Error>> {
    let url = "https://sylvan.apple.com/Videos/comp_L010_C006_PS_v01_SDR_PS_20180925_SDR_2K_AVC.mov";
    let start = std::time::Instant::now();
    let stream = wallpaper::devices::Stream::open(url)?;
    let expected = stream.total();
    let mut buffer = vec![0u8; 1024 * 1024];
    let mut total = 0usize;
    let mut header = Vec::new();
    loop {
        let n = stream.read(&mut buffer)?;
        if n == 0 { break; }
        if header.is_empty() { header.extend_from_slice(&buffer[..n.min(32)]); }
        total += n;
    }
    println!("bytes={total} expected={expected} elapsed={:.2}s route={} ftyp={}", start.elapsed().as_secs_f64(), wallpaper::devices::last_route(), header.windows(4).any(|s| s == b"ftyp"));
    if total == 0 || (expected > 0.0 && (total as f64) < expected) || !header.windows(4).any(|s| s == b"ftyp") { return Err("invalid or incomplete movie".into()); }
    Ok(())
}
