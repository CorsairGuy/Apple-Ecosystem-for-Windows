//! The event channel as a two-way protocol, checked without a sender.
//!
//! The reader in `rx.rs` sees a byte stream: one read can end in the middle of
//! a sealed frame, and one sealed frame can carry more than one RTSP message.
//! This test feeds the receiver side exactly that way — a command sealed by the
//! other end, then a reply to it, cut into pieces smaller than a length prefix —
//! and checks that both messages come out whole, in order, and that the reply
//! carries the CSeq of the command it answers.
//!
//! It does not prove anything about a real Mac: what it proves is that the
//! framing, the decryption and the RTSP split do not lose or merge messages,
//! which is the part that used to be skipped entirely.

use crypto::Channel;
use crypto::kdf::ControlKeys;
use rtsp::{Request, Response};

/// The receiver's keys: it reads `Events-Read` and writes `Events-Write`.
fn keys() -> ControlKeys {
    ControlKeys::accessory_events(&[9u8; 32])
}

/// The sender's keys are the same two, with the directions swapped: what we
/// read with is what it writes with.
fn far_keys() -> ControlKeys {
    let ours = keys();
    ControlKeys {
        read: ours.write,
        write: ours.read,
    }
}

/// One message out of `plain`, in the same order the reader uses: a response
/// starts with the protocol version, a request with its method. The summary
/// is what the parser recovered, not the bytes: a re-encode may order the
/// headers differently, which is not a lost message.
fn take(plain: &mut Vec<u8>) -> Option<String> {
    if plain.starts_with(b"RTSP/") {
        rtsp::decode_response(plain)
            .expect("response parses")
            .map(|response| {
                format!(
                    "response {} cseq={:?} body={}",
                    response.status,
                    response.headers.get("cseq"),
                    response.body.len()
                )
            })
    } else {
        rtsp::decode_request(plain)
            .expect("request parses")
            .map(|request| {
                format!(
                    "request {} {} cseq={:?} body={}",
                    request.method,
                    request.uri,
                    request.headers.get("cseq"),
                    request.body.len()
                )
            })
    }
}

#[test]
fn fragmented_frames_reassemble_into_both_directions() {
    // The far end: it seals what it sends with the mirrored keys.
    let mut far = Channel::new(far_keys());
    // This end: what the reader in start_events() owns.
    let mut near = Channel::new(keys());

    let command = b"POST /command HTTP/1.1\r\nContent-Length: 0\r\nCSeq: 7\r\n\r\n".to_vec();
    let reply = b"RTSP/1.0 200 OK\r\nContent-Length: 0\r\nCSeq: 7\r\n\r\n".to_vec();
    // A request from the sender: nothing in a captured session describes its
    // body, which is why the reader answers 501 instead of inventing one.
    let ask = b"GET /info HTTP/1.1\r\nContent-Length: 0\r\nCSeq: 9\r\n\r\n".to_vec();

    let mut wire = Vec::new();
    far.seal(&command, &mut wire).expect("seal command");
    far.seal(&reply, &mut wire).expect("seal reply");
    far.seal(&ask, &mut wire).expect("seal request");
    assert!(wire.len() > 3, "the fixture has to span several reads");

    // `open()` works on the undecrypted tail that is still buffered and leaves
    // the incomplete remainder in place, which is exactly what the reader keeps
    // between two reads. Feeding it a fresh fragment would drop that remainder.
    let mut tail = Vec::new();
    let mut plain = Vec::new();
    let mut seen: Vec<String> = Vec::new();
    let mut chunks = 0;
    for piece in wire.chunks(3) {
        tail.extend_from_slice(piece);
        near.open(&mut tail, &mut plain).expect("frame opens");
        chunks += 1;
        while let Some(message) = take(&mut plain) {
            seen.push(message);
        }
    }
    assert!(tail.is_empty(), "no undecrypted bytes may be left behind");
    assert_eq!(chunks, wire.len().div_ceil(3));
    assert_eq!(seen.len(), 3, "three messages, not merged and not lost");
    assert_eq!(seen[0], "request POST /command cseq=Some(\"7\") body=0");
    assert_eq!(seen[1], "response 200 cseq=Some(\"7\") body=0");
    assert_eq!(seen[2], "request GET /info cseq=Some(\"9\") body=0");

    // The reply answers the command: the reader drops it from `pending` by
    // CSeq, so a reply that lost its CSeq would never match.
    let mut reply_bytes = reply.clone();
    let parsed = rtsp::decode_response(&mut reply_bytes)
        .expect("response parses")
        .expect("response is complete");
    assert_eq!(parsed.headers.get("cseq"), Some("7"));

    // And the answer this end sends carries the same CSeq in the same
    // protocol version as the request it answers.
    let mut ask_bytes = ask.clone();
    let request = rtsp::decode_request(&mut ask_bytes)
        .expect("request parses")
        .expect("request is complete");
    assert_eq!(request.method.as_str(), "GET");
    let mut answer = Vec::new();
    Response::to(&request, 501).encode(&mut answer);
    let text = String::from_utf8(answer).expect("answer is text");
    // The answer repeats the protocol version of the request it answers.
    assert!(text.starts_with("HTTP/1.1 501"), "got {text:?}");
    assert!(text.contains("CSeq: 9"), "got {text:?}");
}

/// A frame that was tampered with must not open, and the reader must stop
/// instead of trusting the read counter afterwards.
#[test]
fn tampered_frame_is_refused() {
    let mut far = Channel::new(far_keys());
    let mut near = Channel::new(keys());
    let mut wire = Vec::new();
    far.seal(b"POST /command HTTP/1.1\r\nCSeq: 1\r\n\r\n", &mut wire)
        .expect("seal");
    let last = wire.len() - 1;
    wire[last] ^= 0x01;
    let mut plain = Vec::new();
    assert!(near.open(&mut wire, &mut plain).is_err());
}

/// A request from the sender is answered with the protocol's own "not
/// implemented", not with a body nobody has described.
#[test]
fn unknown_request_gets_not_implemented() {
    let mut bytes = b"POST /event HTTP/1.1\r\nContent-Length: 0\r\nCSeq: 41\r\n\r\n".to_vec();
    let request: Request = rtsp::decode_request(&mut bytes)
        .expect("parses")
        .expect("complete");
    let mut answer = Vec::new();
    Response::to(&request, 501).encode(&mut answer);
    let text = String::from_utf8(answer).expect("text");
    assert!(text.contains("501"), "got {text:?}");
    assert!(text.contains("CSeq: 41"), "got {text:?}");
}
