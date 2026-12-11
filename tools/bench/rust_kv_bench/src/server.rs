// Matched single-threaded nonblocking RESP2 KV server in Rust (zero external crates).
// Uses kqueue on macOS, poll(2) on Linux and WSAPoll on Windows, matching pkg/kv's architecture.
use std::collections::HashMap;
use std::env;
use std::io::{self, Read, Write};
use std::net::{TcpListener, TcpStream};
#[cfg(unix)]
use std::os::unix::io::AsRawFd;
#[cfg(windows)]
use std::os::windows::io::AsRawSocket;

#[cfg(unix)]
fn descriptor(s: &impl AsRawFd) -> i32 { s.as_raw_fd() }
#[cfg(windows)]
fn descriptor(s: &impl AsRawSocket) -> std::os::windows::io::RawSocket { s.as_raw_socket() }

#[cfg(target_os = "macos")]
mod poller {
    use std::io;
    use std::ptr;

    const EVFILT_READ: i16 = -1;
    const EVFILT_WRITE: i16 = -2;
    const EV_ADD: u16 = 0x0001;
    const EV_DELETE: u16 = 0x0002;
    const EV_ONESHOT: u16 = 0x0010;

    #[repr(C)]
    #[derive(Clone, Copy)]
    struct KEvent {
        ident: usize,
        filter: i16,
        flags: u16,
        fflags: u32,
        data: isize,
        udata: usize,
    }

    extern "C" {
        fn kqueue() -> i32;
        fn kevent(
            kq: i32,
            changelist: *const KEvent,
            nchanges: i32,
            eventlist: *mut KEvent,
            nevents: i32,
            timeout: *const libc_timespec,
        ) -> i32;
        fn close(fd: i32) -> i32;
    }

    #[repr(C)]
    struct libc_timespec {
        tv_sec: isize,
        tv_nsec: isize,
    }

    pub struct Queue {
        kq: i32,
    }

    impl Queue {
        pub fn new() -> io::Result<Self> {
            let kq = unsafe { kqueue() };
            if kq < 0 {
                return Err(io::Error::last_os_error());
            }
            Ok(Self { kq })
        }

        pub fn arm(&mut self, fd: i32, read: bool, write: bool, token: usize) {
            let mut evs = [KEvent { ident: 0, filter: 0, flags: 0, fflags: 0, data: 0, udata: 0 }; 2];
            let mut n = 0;
            if read {
                evs[n] = KEvent {
                    ident: fd as usize,
                    filter: EVFILT_READ,
                    flags: EV_ADD | EV_ONESHOT,
                    fflags: 0,
                    data: 0,
                    udata: token,
                };
                n += 1;
            }
            if write {
                evs[n] = KEvent {
                    ident: fd as usize,
                    filter: EVFILT_WRITE,
                    flags: EV_ADD | EV_ONESHOT,
                    fflags: 0,
                    data: 0,
                    udata: token,
                };
                n += 1;
            }
            if n > 0 {
                unsafe { kevent(self.kq, evs.as_ptr(), n as i32, ptr::null_mut(), 0, ptr::null()) };
            }
        }

        pub fn remove(&mut self, fd: i32) {
            let evs = [
                KEvent { ident: fd as usize, filter: EVFILT_READ, flags: EV_DELETE, fflags: 0, data: 0, udata: 0 },
                KEvent { ident: fd as usize, filter: EVFILT_WRITE, flags: EV_DELETE, fflags: 0, data: 0, udata: 0 },
            ];
            unsafe {
                kevent(self.kq, &evs[0], 1, ptr::null_mut(), 0, ptr::null());
                kevent(self.kq, &evs[1], 1, ptr::null_mut(), 0, ptr::null());
            }
        }

        pub fn wait(&mut self, tokens: &mut [usize; 64]) -> usize {
            let mut evs = [KEvent { ident: 0, filter: 0, flags: 0, fflags: 0, data: 0, udata: 0 }; 64];
            let n = unsafe { kevent(self.kq, ptr::null(), 0, evs.as_mut_ptr(), 64, ptr::null()) };
            if n <= 0 {
                return 0;
            }
            let n = n as usize;
            for i in 0..n {
                tokens[i] = evs[i].udata;
            }
            n
        }
    }

    impl Drop for Queue {
        fn drop(&mut self) {
            unsafe { close(self.kq) };
        }
    }
}

#[cfg(any(target_os = "linux", windows))]
mod poller {
    use std::io;

    #[cfg(target_os = "linux")]
    type Descriptor = i32;
    #[cfg(windows)]
    type Descriptor = std::os::windows::io::RawSocket;

    #[repr(C)]
    #[derive(Clone, Copy)]
    struct PollFd {
        fd: Descriptor,
        events: i16,
        revents: i16,
    }

    #[cfg(target_os = "linux")]
    extern "C" {
        fn poll(fds: *mut PollFd, count: usize, timeout: i32) -> i32;
    }

    #[cfg(windows)]
    #[link(name = "ws2_32")]
    extern "system" {
        fn WSAPoll(fds: *mut PollFd, count: u32, timeout: i32) -> i32;
    }

    pub struct Queue {
        descriptors: Vec<PollFd>,
        tokens: Vec<usize>,
    }

    impl Queue {
        pub fn new() -> io::Result<Self> {
            Ok(Self { descriptors: Vec::new(), tokens: Vec::new() })
        }

        pub fn arm(&mut self, fd: Descriptor, read: bool, write: bool, token: usize) {
            #[cfg(target_os = "linux")]
            let events = i16::from(read) | (i16::from(write) << 2); // POLLIN, POLLOUT
            #[cfg(windows)]
            let events = (i16::from(read) << 8) | (i16::from(write) << 4); // POLLRDNORM, POLLWRNORM
            self.descriptors.push(PollFd { fd, events, revents: 0 });
            self.tokens.push(token);
        }

        pub fn remove(&mut self, fd: Descriptor) {
            if let Some(i) = self.descriptors.iter().position(|p| p.fd == fd) {
                self.descriptors.swap_remove(i);
                self.tokens.swap_remove(i);
            }
        }

        pub fn wait(&mut self, tokens: &mut [usize; 64]) -> usize {
            #[cfg(windows)]
            let ready = unsafe { WSAPoll(self.descriptors.as_mut_ptr(), self.descriptors.len() as u32, -1) };
            #[cfg(target_os = "linux")]
            let ready = unsafe { poll(self.descriptors.as_mut_ptr(), self.descriptors.len(), -1) };
            if ready <= 0 { return 0; }
            let mut n = 0;
            let mut pending = 0;
            // Keep undispatched descriptors ahead of those rearmed by the server.
            for i in 0..self.descriptors.len() {
                if self.descriptors[i].revents != 0 && n < tokens.len() {
                    tokens[n] = self.tokens[i];
                    n += 1;
                } else {
                    self.descriptors[pending] = self.descriptors[i];
                    self.tokens[pending] = self.tokens[i];
                    pending += 1;
                }
            }
            self.descriptors.truncate(pending);
            self.tokens.truncate(pending);
            n
        }
    }
}

enum Value {
    Bytes(Vec<u8>),
    Int(i64),
}

struct Client {
    stream: TcpStream,
    read_buf: Vec<u8>,
    read_pos: usize,
    write_buf: Vec<u8>,
    write_pos: usize,
    args: Vec<(usize, usize)>,
    closed: bool,
}

impl Client {
    fn new(stream: TcpStream) -> Self {
        Self {
            stream,
            read_buf: Vec::with_capacity(4096),
            read_pos: 0,
            write_buf: Vec::with_capacity(4096),
            write_pos: 0,
            args: Vec::with_capacity(8),
            closed: false,
        }
    }
}

#[inline]
fn find_crlf(buf: &[u8], pos: usize) -> Option<usize> {
    let mut i = pos;
    let n = buf.len();
    while i + 1 < n {
        if buf[i] == b'\r' && buf[i + 1] == b'\n' {
            return Some(i);
        }
        i += 1;
    }
    None
}

#[inline]
fn parse_usize(buf: &[u8], start: usize, end: usize) -> Option<usize> {
    if start >= end {
        return None;
    }
    let mut acc: usize = 0;
    for &b in &buf[start..end] {
        if !b.is_ascii_digit() {
            return None;
        }
        acc = acc.checked_mul(10)?.checked_add((b - b'0') as usize)?;
    }
    Some(acc)
}

#[inline]
fn parse_i64(buf: &[u8]) -> Option<i64> {
    std::str::from_utf8(buf).ok()?.parse::<i64>().ok()
}

fn parse_command(buf: &[u8], pos: usize, args: &mut Vec<(usize, usize)>) -> Result<Option<usize>, ()> {
    args.clear();
    let n = buf.len();
    if pos >= n {
        return Ok(None);
    }
    if buf[pos] == b'*' {
        let crlf = match find_crlf(buf, pos + 1) {
            Some(i) => i,
            None => return Ok(None),
        };
        let count = parse_usize(buf, pos + 1, crlf).ok_or(())?;
        let mut cur = crlf + 2;
        for _ in 0..count {
            if cur >= n {
                return Ok(None);
            }
            if buf[cur] != b'$' {
                return Err(());
            }
            let len_end = match find_crlf(buf, cur + 1) {
                Some(i) => i,
                None => return Ok(None),
            };
            let blen = parse_usize(buf, cur + 1, len_end).ok_or(())?;
            let data_start = len_end + 2;
            let data_end = data_start + blen;
            if data_end + 2 > n {
                return Ok(None);
            }
            if buf[data_end] != b'\r' || buf[data_end + 1] != b'\n' {
                return Err(());
            }
            args.push((data_start, data_end));
            cur = data_end + 2;
        }
        return Ok(Some(cur));
    }
    Err(())
}

#[inline]
fn write_u64(out: &mut Vec<u8>, mut v: u64) {
    if v < 10 {
        out.push(b'0' + v as u8);
        return;
    }
    let mut tmp = [0u8; 20];
    let mut pos = 20;
    while v > 0 {
        pos -= 1;
        tmp[pos] = b'0' + (v % 10) as u8;
        v /= 10;
    }
    out.extend_from_slice(&tmp[pos..20]);
}

#[inline]
fn write_i64(out: &mut Vec<u8>, v: i64) {
    if v >= 0 {
        write_u64(out, v as u64);
    } else {
        out.push(b'-');
        write_u64(out, v.unsigned_abs());
    }
}

#[inline]
fn write_bulk(out: &mut Vec<u8>, data: &[u8]) {
    out.push(b'$');
    write_u64(out, data.len() as u64);
    out.extend_from_slice(b"\r\n");
    out.extend_from_slice(data);
    out.extend_from_slice(b"\r\n");
}

#[inline]
fn write_bulk_int(out: &mut Vec<u8>, n: i64) {
    let mut tmp = [0u8; 24];
    let mut pos = 24;
    let neg = n < 0;
    let mut mag = n.unsigned_abs();
    if mag == 0 {
        pos -= 1;
        tmp[pos] = b'0';
    } else {
        while mag > 0 {
            pos -= 1;
            tmp[pos] = b'0' + (mag % 10) as u8;
            mag /= 10;
        }
    }
    if neg {
        pos -= 1;
        tmp[pos] = b'-';
    }
    write_bulk(out, &tmp[pos..24]);
}

fn dispatch(store: &mut HashMap<String, Value>, buf: &[u8], args: &[(usize, usize)], out: &mut Vec<u8>) {
    let cmd = &buf[args[0].0..args[0].1];
    if cmd.eq_ignore_ascii_case(b"GET") {
        if args.len() != 2 {
            out.extend_from_slice(b"-ERR wrong number of arguments\r\n");
            return;
        }
        let key = match std::str::from_utf8(&buf[args[1].0..args[1].1]) {
            Ok(s) => s,
            Err(_) => {
                out.extend_from_slice(b"-ERR invalid UTF-8 key\r\n");
                return;
            }
        };
        match store.get(key) {
            Some(Value::Bytes(bs)) => write_bulk(out, bs),
            Some(Value::Int(n)) => write_bulk_int(out, *n),
            None => out.extend_from_slice(b"$-1\r\n"),
        }
    } else if cmd.eq_ignore_ascii_case(b"SET") {
        if args.len() < 3 {
            out.extend_from_slice(b"-ERR wrong number of arguments\r\n");
            return;
        }
        let key = match std::str::from_utf8(&buf[args[1].0..args[1].1]) {
            Ok(s) => s,
            Err(_) => {
                out.extend_from_slice(b"-ERR invalid UTF-8 key\r\n");
                return;
            }
        };
        let val = buf[args[2].0..args[2].1].to_vec();
        if let Some(slot) = store.get_mut(key) {
            *slot = Value::Bytes(val);
        } else {
            store.insert(key.to_owned(), Value::Bytes(val));
        }
        out.extend_from_slice(b"+OK\r\n");
    } else if cmd.eq_ignore_ascii_case(b"INCR") {
        if args.len() != 2 {
            out.extend_from_slice(b"-ERR wrong number of arguments\r\n");
            return;
        }
        let key = match std::str::from_utf8(&buf[args[1].0..args[1].1]) {
            Ok(s) => s,
            Err(_) => {
                out.extend_from_slice(b"-ERR invalid UTF-8 key\r\n");
                return;
            }
        };
        let next = if let Some(slot) = store.get_mut(key) {
            let cur = match slot {
                Value::Int(n) => *n,
                Value::Bytes(bs) => match parse_i64(bs) {
                    Some(v) => v,
                    None => {
                        out.extend_from_slice(b"-ERR value is not an integer\r\n");
                        return;
                    }
                },
            };
            let v = cur + 1;
            *slot = Value::Int(v);
            v
        } else {
            store.insert(key.to_owned(), Value::Int(1));
            1
        };
        out.push(b':');
        write_i64(out, next);
        out.extend_from_slice(b"\r\n");
    } else if cmd.eq_ignore_ascii_case(b"MGET") {
        out.push(b'*');
        write_u64(out, (args.len() - 1) as u64);
        out.extend_from_slice(b"\r\n");
        for &(s, e) in &args[1..] {
            if let Ok(key) = std::str::from_utf8(&buf[s..e]) {
                match store.get(key) {
                    Some(Value::Bytes(bs)) => write_bulk(out, bs),
                    Some(Value::Int(n)) => write_bulk_int(out, *n),
                    None => out.extend_from_slice(b"$-1\r\n"),
                }
            } else {
                out.extend_from_slice(b"$-1\r\n");
            }
        }
    } else if cmd.eq_ignore_ascii_case(b"PING") {
        out.extend_from_slice(b"+PONG\r\n");
    } else if cmd.eq_ignore_ascii_case(b"FLUSHDB") {
        store.clear();
        out.extend_from_slice(b"+OK\r\n");
    } else {
        out.extend_from_slice(b"-ERR unknown command\r\n");
    }
}

fn compact(buf: &mut Vec<u8>, pos: &mut usize) {
    if *pos == 0 {
        return;
    }
    if *pos >= buf.len() {
        buf.clear();
        *pos = 0;
    } else if *pos >= 4096 && *pos * 2 >= buf.len() {
        let rem = buf.len() - *pos;
        buf.copy_within(*pos.., 0);
        buf.truncate(rem);
        *pos = 0;
    }
}

fn flush_writes(c: &mut Client) {
    while c.write_pos < c.write_buf.len() {
        match c.stream.write(&c.write_buf[c.write_pos..]) {
            Ok(0) => {
                c.closed = true;
                return;
            }
            Ok(n) => c.write_pos += n,
            Err(ref e) if e.kind() == io::ErrorKind::WouldBlock => break,
            Err(_) => {
                c.closed = true;
                c.write_buf.clear();
                c.write_pos = 0;
                return;
            }
        }
    }
    compact(&mut c.write_buf, &mut c.write_pos);
}

fn main() -> io::Result<()> {
    let port: u16 = env::args().nth(1).and_then(|s| s.parse().ok()).unwrap_or(0);
    let listener = TcpListener::bind(("127.0.0.1", port))?;
    listener.set_nonblocking(true)?;
    let bound = listener.local_addr()?.port();
    println!("READY {}", bound);
    let _ = io::stdout().flush();

    let mut queue = poller::Queue::new()?;
    const LISTENER_TOK: usize = usize::MAX;
    let lfd = descriptor(&listener);
    queue.arm(lfd, true, false, LISTENER_TOK);

    let mut store: HashMap<String, Value> = HashMap::new();
    let mut clients: Vec<Option<Client>> = Vec::new();
    let mut free_slots: Vec<usize> = Vec::new();
    let mut tokens = [0usize; 64];
    let mut tmp = [0u8; 16384];

    loop {
        let n = queue.wait(&mut tokens);
        for i in 0..n {
            let tok = tokens[i];
            if tok == LISTENER_TOK {
                loop {
                    match listener.accept() {
                        Ok((stream, _)) => {
                            let _ = stream.set_nonblocking(true);
                            let _ = stream.set_nodelay(true);
                            let fd = descriptor(&stream);
                            let idx = if let Some(slot) = free_slots.pop() {
                                clients[slot] = Some(Client::new(stream));
                                slot
                            } else {
                                let idx = clients.len();
                                clients.push(Some(Client::new(stream)));
                                idx
                            };
                            queue.arm(fd, true, false, idx);
                        }
                        Err(ref e) if e.kind() == io::ErrorKind::WouldBlock => break,
                        Err(_) => break,
                    }
                }
                queue.arm(lfd, true, false, LISTENER_TOK);
            } else {
                let Some(Some(c)) = clients.get_mut(tok) else { continue };
                let fd = descriptor(&c.stream);
                flush_writes(c);
                while !c.closed {
                    match c.stream.read(&mut tmp) {
                        Ok(0) => {
                            c.closed = true;
                            break;
                        }
                        Ok(k) => c.read_buf.extend_from_slice(&tmp[..k]),
                        Err(ref e) if e.kind() == io::ErrorKind::WouldBlock => break,
                        Err(_) => {
                            c.closed = true;
                            break;
                        }
                    }
                }
                while c.read_pos < c.read_buf.len() {
                    match parse_command(&c.read_buf, c.read_pos, &mut c.args) {
                        Ok(Some(next)) => {
                            c.read_pos = next;
                            if !c.args.is_empty() {
                                dispatch(&mut store, &c.read_buf, &c.args, &mut c.write_buf);
                            }
                        }
                        Ok(None) => break,
                        Err(()) => {
                            c.closed = true;
                            break;
                        }
                    }
                }
                compact(&mut c.read_buf, &mut c.read_pos);
                flush_writes(c);
                let want_write = c.write_pos < c.write_buf.len();
                if c.closed && !want_write {
                    queue.remove(fd);
                    clients[tok] = None;
                    free_slots.push(tok);
                } else {
                    queue.arm(fd, true, want_write, tok);
                }
            }
        }
    }
}
