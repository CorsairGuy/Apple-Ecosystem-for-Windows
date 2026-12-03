//! Machine-readable wire trace (JSONL, one line per event).
//!
//! Same format as the core receiver: see `docs/WIRE-TRACE-FORMAT.md` in the
//! AirPlay repository. The module is duplicated here on purpose — this crate
//! is pinned to a fixed core revision, so it cannot import the core module
//! until that revision moves. The format is locked by a shared literal line
//! test on both sides.
//!
//! Enabled with `AIRPLAY_TRACE=<path>`; without it every call is a no-op.
//! Bodies are never logged: the core side records them, this side records
//! only what Windows adds — process lifecycle and the helper it starts.

use std::borrow::Cow;
use std::fs::{File, OpenOptions};
use std::io::Write;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Mutex, OnceLock};
use std::time::{Instant, SystemTime, UNIX_EPOCH};

/// Version of the line format.
pub const VERSION: u64 = 1;

/// Event field value.
#[derive(Debug, Clone, PartialEq)]
pub enum Val<'a> {
    Str(Cow<'a, str>),
    U64(u64),
    I64(i64),
    F64(f64),
    Bool(bool),
    Null,
}

impl<'a> Val<'a> {
    pub fn str(value: impl Into<Cow<'a, str>>) -> Self {
        Val::Str(value.into())
    }

    fn render(&self) -> String {
        match self {
            Val::Str(s) => quote(s),
            Val::U64(n) => n.to_string(),
            Val::I64(n) => n.to_string(),
            Val::F64(v) => {
                if v.is_finite() {
                    format!("{v:.3}")
                } else {
                    "null".to_string()
                }
            }
            Val::Bool(b) => b.to_string(),
            Val::Null => "null".to_string(),
        }
    }
}

struct Tracer {
    file: Mutex<File>,
    seq: AtomicU64,
    start: Instant,
}

static TRACER: OnceLock<Option<Tracer>> = OnceLock::new();

/// Whether the trace is on.
pub fn enabled() -> bool {
    tracer().is_some()
}

fn tracer() -> Option<&'static Tracer> {
    TRACER
        .get_or_init(|| {
            let path = std::env::var_os("AIRPLAY_TRACE")?;
            if path.is_empty() {
                return None;
            }
            let file = OpenOptions::new()
                .create(true)
                .append(true)
                .open(&path)
                .map_err(|error| {
                    tracing::warn!(%error, "AIRPLAY_TRACE: file did not open, trace disabled");
                    error
                })
                .ok()?;
            Some(Tracer {
                file: Mutex::new(file),
                seq: AtomicU64::new(0),
                start: Instant::now(),
            })
        })
        .as_ref()
}

/// Appends one event.
pub fn emit(src: &str, ev: &str, sess: Option<u64>, fields: &[(&str, Val<'_>)]) {
    let Some(t) = tracer() else {
        return;
    };
    let seq = t.seq.fetch_add(1, Ordering::Relaxed);
    let ts = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0);
    let up_us = t.start.elapsed().as_micros() as u64;
    let line = render(VERSION, seq, ts, up_us, src, ev, sess, fields);
    if let Ok(mut file) = t.file.lock() {
        let _ = file.write_all(line.as_bytes());
        let _ = file.write_all(b"\n");
        let _ = file.flush();
    }
}

/// Renders one line; separate from writing for tests and the shared fixture.
pub fn render(
    version: u64,
    seq: u64,
    ts_ms: u64,
    up_us: u64,
    src: &str,
    ev: &str,
    sess: Option<u64>,
    fields: &[(&str, Val<'_>)],
) -> String {
    let mut out = String::with_capacity(160);
    out.push_str("{\"v\":");
    out.push_str(&version.to_string());
    out.push_str(",\"seq\":");
    out.push_str(&seq.to_string());
    out.push_str(",\"ts\":");
    out.push_str(&ts_ms.to_string());
    out.push_str(",\"up_ms\":");
    out.push_str(&format!("{:.3}", up_us as f64 / 1000.0));
    out.push_str(",\"src\":");
    out.push_str(&quote(src));
    out.push_str(",\"ev\":");
    out.push_str(&quote(ev));
    out.push_str(",\"sess\":");
    match sess {
        Some(id) => out.push_str(&id.to_string()),
        None => out.push_str("null"),
    }
    out.push_str(",\"f\":{");
    for (i, (key, value)) in fields.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        out.push_str(&quote(key));
        out.push(':');
        out.push_str(&value.render());
    }
    out.push_str("}}");
    out
}

fn quote(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 2);
    out.push('"');
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

/// Process-level event: what Windows started or stopped.
pub fn lifecycle(component: &str, action: &str) {
    emit(
        "win",
        "app.lifecycle",
        None,
        &[
            ("component", Val::str(component)),
            ("action", Val::str(action)),
        ],
    );
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn fixture_line_matches_the_core() {
        // Byte-for-byte the line the core module asserts in
        // `services/media/src/wire.rs::tests::fixture_line_is_stable`.
        let line = render(
            1,
            0,
            1_764_752_400_123,
            12_500,
            "core",
            "rtsp.request",
            None,
            &[
                ("method", Val::str("GET")),
                ("path", Val::str("/info")),
                ("peer", Val::str("127.0.0.1")),
                ("body_len", Val::U64(0)),
                ("body", Val::str("cbf29ce484222325")),
            ],
        );
        assert_eq!(
            line,
            "{\"v\":1,\"seq\":0,\"ts\":1764752400123,\"up_ms\":12.500,\"src\":\"core\",\
             \"ev\":\"rtsp.request\",\"sess\":null,\"f\":{\"method\":\"GET\",\"path\":\"/info\",\
             \"peer\":\"127.0.0.1\",\"body_len\":0,\"body\":\"cbf29ce484222325\"}}"
        );
    }

    #[test]
    fn windows_events_use_the_same_envelope() {
        let line = render(
            1,
            7,
            1,
            0,
            "win",
            "app.lifecycle",
            None,
            &[
                ("component", Val::str("receiver")),
                ("action", Val::str("started")),
            ],
        );
        assert!(line.starts_with("{\"v\":1,\"seq\":7,"));
        assert!(line.contains("\"src\":\"win\""));
        assert!(line.ends_with(",\"f\":{\"component\":\"receiver\",\"action\":\"started\"}}"));
    }
}
