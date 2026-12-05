#![allow(clippy::unwrap_used, clippy::expect_used)]
//! Phase 5: the Python presence client and the Rust one, run against identical fake Discord IPC
//! servers, publish the same frame sequence. The only differences allowed are the random nonce
//! and the wall-clock start (both are normalised).
#![cfg(unix)]

mod common;

use std::io::{Read, Write};
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::PathBuf;
use std::process::Command;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use port_core::discord_presence::Presence;
use serde_json::Value;

use common::{python, repo};

fn frame(opcode: u32, body: &[u8]) -> Vec<u8> {
    let mut out = Vec::new();
    out.extend_from_slice(&opcode.to_le_bytes());
    out.extend_from_slice(&(body.len() as u32).to_le_bytes());
    out.extend_from_slice(body);
    out
}

fn read_frame(stream: &mut UnixStream) -> (u32, Vec<u8>) {
    let mut header = [0u8; 8];
    stream.read_exact(&mut header).unwrap();
    let opcode = u32::from_le_bytes([header[0], header[1], header[2], header[3]]);
    let length = u32::from_le_bytes([header[4], header[5], header[6], header[7]]) as usize;
    let mut body = vec![0u8; length];
    stream.read_exact(&mut body).unwrap();
    (opcode, body)
}

/// Fake Discord: READY after the handshake, acknowledge the activity, then collect the clear and
/// close frames.
fn serve(listener: UnixListener) -> Vec<(u32, Value)> {
    let (mut stream, _) = listener.accept().unwrap();
    stream
        .set_read_timeout(Some(Duration::from_secs(10)))
        .unwrap();
    let mut frames = Vec::new();
    let (opcode, body) = read_frame(&mut stream);
    assert_eq!(opcode, 0, "a handshake first");
    frames.push((opcode, serde_json::from_slice(&body).unwrap()));
    stream.write_all(&frame(1, br#"{"evt":"READY"}"#)).unwrap();
    let (opcode, body) = read_frame(&mut stream);
    assert_eq!(opcode, 1);
    frames.push((opcode, serde_json::from_slice(&body).unwrap()));
    stream.write_all(&frame(1, b"{}")).unwrap();
    for _ in 0..2 {
        let (opcode, body) = read_frame(&mut stream);
        frames.push((opcode, serde_json::from_slice(&body).unwrap()));
    }
    frames
}

/// Replace the nonce and the start timestamp with stable placeholders.
fn shape(frames: &[(u32, Value)]) -> Vec<(u32, Value)> {
    frames
        .iter()
        .map(|(opcode, value)| {
            let mut value = value.clone();
            if let Some(object) = value.as_object_mut() {
                if object.contains_key("nonce") {
                    object.insert("nonce".to_string(), Value::from("<nonce>"));
                }
            }
            if let Some(start) = value
                .get_mut("args")
                .and_then(|args| args.get_mut("activity"))
                .and_then(|activity| activity.get_mut("timestamps"))
                .and_then(|timestamps| timestamps.get_mut("start"))
            {
                *start = Value::from("<start>");
            }
            (*opcode, value)
        })
        .collect()
}

#[test]
fn python_and_rust_publish_the_same_presence_frames() {
    let dir = tempfile::tempdir().unwrap();
    let py_dir = dir.path().join("py");
    let rs_dir = dir.path().join("rs");
    std::fs::create_dir_all(&py_dir).unwrap();
    std::fs::create_dir_all(&rs_dir).unwrap();
    let py_listener = UnixListener::bind(py_dir.join("discord-ipc-0")).unwrap();
    let rs_socket: PathBuf = rs_dir.join("discord-ipc-0");
    let rs_listener = UnixListener::bind(&rs_socket).unwrap();
    let py_server = std::thread::spawn(move || serve(py_listener));
    let rs_server = std::thread::spawn(move || serve(rs_listener));

    let mut child = Command::new(python())
        .arg(repo().join("crates/port-run/tests/python/discord_probe.py"))
        .arg(repo())
        .env("XDG_RUNTIME_DIR", &py_dir)
        .env("TMPDIR", &py_dir)
        .env_remove("EXMBO_DISCORD")
        .env_remove("EXMBO_DISCORD_ID")
        .env_remove("SANCTUARY_DISCORD")
        .env_remove("SANCTUARY_DISCORD_ID")
        .spawn()
        .expect("run the Python presence client");
    let mut presence =
        Presence::with_candidates(vec![rs_socket], Some("123".to_string()), Some(42));
    let status = child.wait().unwrap();
    presence.close();
    let py_frames = py_server.join().unwrap();
    let rs_frames = rs_server.join().unwrap();

    assert!(status.success());
    assert_eq!(py_frames.len(), 4);
    for (index, (_opcode, value)) in py_frames.iter().enumerate() {
        if let Some(nonce) = value.get("nonce").and_then(Value::as_str) {
            assert_eq!(nonce.len(), 36, "frame {index} nonce is a UUID");
        }
    }
    let start = py_frames[1]
        .1
        .pointer("/args/activity/timestamps/start")
        .and_then(Value::as_i64)
        .unwrap();
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap()
        .as_secs() as i64;
    assert!((now - start).abs() < 30, "the start timestamp is now");
    assert_eq!(shape(&py_frames), shape(&rs_frames));
}
