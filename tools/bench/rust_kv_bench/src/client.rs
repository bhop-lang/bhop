// Multi-client pipelined RESP2 benchmark driver (zero external crates).
use std::env;
use std::io::{Read, Write};
use std::net::TcpStream;
use std::thread;
use std::time::Instant;

fn encode_cmd(out: &mut Vec<u8>, parts: &[&str]) {
    out.extend_from_slice(format!("*{}\r\n", parts.len()).as_bytes());
    for p in parts {
        out.extend_from_slice(format!("${}\r\n{}\r\n", p.len(), p).as_bytes());
    }
}

fn read_n_replies(stream: &mut TcpStream, count: usize, buf: &mut Vec<u8>, tmp: &mut [u8]) {
    let mut seen = 0usize;
    let mut pos = 0usize;
    while seen < count {
        // Parse RESP2 replies in buf[pos..].
        loop {
            if pos >= buf.len() {
                break;
            }
            let prefix = buf[pos];
            let crlf = match buf[pos..].windows(2).position(|w| w == b"\r\n") {
                Some(rel) => pos + rel,
                None => break,
            };
            match prefix {
                b'+' | b'-' | b':' => {
                    pos = crlf + 2;
                    seen += 1;
                }
                b'$' => {
                    let s = std::str::from_utf8(&buf[pos + 1..crlf]).unwrap();
                    let len: isize = s.parse().unwrap();
                    if len < 0 {
                        pos = crlf + 2;
                        seen += 1;
                    } else {
                        let end = crlf + 2 + (len as usize) + 2;
                        if end > buf.len() {
                            break;
                        }
                        pos = end;
                        seen += 1;
                    }
                }
                b'*' => {
                    let s = std::str::from_utf8(&buf[pos + 1..crlf]).unwrap();
                    let n_elems: usize = s.parse().unwrap();
                    let mut cur = crlf + 2;
                    let mut ok = true;
                    for _ in 0..n_elems {
                        if cur >= buf.len() {
                            ok = false;
                            break;
                        }
                        let c2 = match buf[cur..].windows(2).position(|w| w == b"\r\n") {
                            Some(rel) => cur + rel,
                            None => {
                                ok = false;
                                break;
                            }
                        };
                        let ls = std::str::from_utf8(&buf[cur + 1..c2]).unwrap();
                        let blen: isize = ls.parse().unwrap();
                        if blen < 0 {
                            cur = c2 + 2;
                        } else {
                            let end = c2 + 2 + (blen as usize) + 2;
                            if end > buf.len() {
                                ok = false;
                                break;
                            }
                            cur = end;
                        }
                    }
                    if !ok {
                        break;
                    }
                    pos = cur;
                    seen += 1;
                }
                _ => panic!("unexpected RESP prefix: {}", prefix),
            }
            if seen >= count {
                break;
            }
        }
        if seen >= count {
            break;
        }
        let n = stream.read(tmp).expect("read failed");
        assert!(n > 0, "unexpected EOF");
        buf.extend_from_slice(&tmp[..n]);
    }
    if pos >= buf.len() {
        buf.clear();
    } else {
        buf.drain(..pos);
    }
}

fn main() {
    let args: Vec<String> = env::args().collect();
    // Usage: kv-client <port> <workload> <clients> <pipeline> <batches_per_client>
    let port: u16 = args[1].parse().unwrap();
    let workload = args[2].as_str();
    let clients: usize = args[3].parse().unwrap();
    let pipeline: usize = args[4].parse().unwrap();
    let batches: usize = args[5].parse().unwrap();

    // Pre-populate 1024 keys for GET / MGET / INCR.
    {
        let mut s = TcpStream::connect(("127.0.0.1", port)).unwrap();
        let _ = s.set_nodelay(true);
        let mut req = Vec::new();
        encode_cmd(&mut req, &["FLUSHDB"]);
        let val = "0123456789abcdef0123456789abcdef"; // 32 bytes
        for i in 0..1024 {
            let k = format!("key:{:04}", i);
            if workload == "incr" {
                encode_cmd(&mut req, &["SET", &k, "0"]);
            } else {
                encode_cmd(&mut req, &["SET", &k, val]);
            }
        }
        s.write_all(&req).unwrap();
        let mut rbuf = Vec::new();
        let mut tmp = [0u8; 8192];
        read_n_replies(&mut s, 1025, &mut rbuf, &mut tmp);
    }

    // Pre-build a pipeline batch per client.
    let mut payloads: Vec<Vec<u8>> = Vec::with_capacity(clients);
    let val = "0123456789abcdef0123456789abcdef";
    for cid in 0..clients {
        let mut batch = Vec::new();
        for j in 0..pipeline {
            let kidx = (cid * 97 + j * 13) % 1024;
            let k = format!("key:{:04}", kidx);
            match workload {
                "set" => encode_cmd(&mut batch, &["SET", &k, val]),
                "get" => encode_cmd(&mut batch, &["GET", &k]),
                "incr" => encode_cmd(&mut batch, &["INCR", &k]),
                "mget8" => {
                    let ks: Vec<String> = (0..8).map(|o| format!("key:{:04}", (kidx + o) % 1024)).collect();
                    let mut parts: Vec<&str> = Vec::with_capacity(9);
                    parts.push("MGET");
                    for s in &ks {
                        parts.push(s.as_str());
                    }
                    encode_cmd(&mut batch, &parts);
                }
                _ => panic!("unknown workload {}", workload),
            }
        }
        payloads.push(batch);
    }

    let t0 = Instant::now();
    let mut handles = Vec::with_capacity(clients);
    for payload in payloads {
        handles.push(thread::spawn(move || {
            let mut s = TcpStream::connect(("127.0.0.1", port)).unwrap();
            let _ = s.set_nodelay(true);
            let mut rbuf = Vec::with_capacity(4096);
            let mut tmp = [0u8; 16384];
            for _ in 0..batches {
                s.write_all(&payload).unwrap();
                read_n_replies(&mut s, pipeline, &mut rbuf, &mut tmp);
            }
        }));
    }
    for h in handles {
        h.join().unwrap();
    }
    let elapsed_ns = t0.elapsed().as_nanos() as u64;
    let total_ops = (clients * pipeline * batches) as u64;
    let ops_per_sec = (total_ops as f64) / (elapsed_ns as f64 / 1e9);
    println!(
        "{{\"ops\": {}, \"elapsed_ns\": {}, \"ops_per_sec\": {:.1}}}",
        total_ops, elapsed_ns, ops_per_sec
    );
}
