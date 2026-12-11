# `pkg/posix`

Unix systems programming wrappers for BunnyHopper, normalizing macOS and Linux ABI
differences behind a thin C11 shim (`shim.c`) while keeping `lib/std/` portable.

## Capabilities

- `create_new(path, mode)` exclusively creates a regular file, applying the
  requested permission bits at creation subject to the process umask. It returns
  a read/write `std/fs.File` owning the descriptor. Like `File.from_raw_fd`,
  that file has no stored path. A name that already exists gives `AlreadyExists`.
- `file_mode(path)` follows symbolic links and returns `st_mode & 0o7777`.
  Both operations report `std/io.IoError`.

- **Process & identity (`posix.bhop`):** `getpid`, `getppid`, `getuid`, `geteuid`,
  `getgid`, `getegid`, `umask`, `isatty`, and `uname() -> UtsName`.
- **Portable signals (`posix.bhop`, `signal.bhop`):** `Signal` enum (`Hup`, `Int`,
  `Quit`, `Kill`, `Usr1`, `Usr2`, `Pipe`, `Alrm`, `Term`, `Chld`, `Cont`,
  `Stop`, `Tstp`, `Winch`) with host OS signal mapping (`host_number()`),
  `kill(pid, sig)`, `raise_sig(sig)`, and RAII async-signal-safe
  `SignalWatcher.watch(sigs)` implementing `std/wait.Selectable[Signal]`
  (`wait_event`, `wait_for_event`, `read_watch()` for `std/wait.WaitSet[T]`,
  plus `wait(timeout_ms)`, `try_next()`, and `fd()`).
- **Pipes & FD control (`posix.bhop`):** RAII `Pipe` (`FD_CLOEXEC`, optional
  `O_NONBLOCK`, poll-timed `read`, `write`, `write_str`, `read_watch()` for
  `std/wait.WaitSet[T]`), `set_nonblock`, `dup2`.
- **Advisory file locking (`posix.bhop`):** `flock_fd`, `funlock_fd`, and RAII
  `FileLock.acquire(path, mode, nonblock)`.
- **Resource limits (`rlimit.bhop`):** `getrlimit` / `setrlimit` for `NoFile`,
  `Stack`, `Core`, `Cpu`, `AddressSpace`, and `FileSize` with normalized
  `RLIM_INFINITY`.
- **Pseudo-terminals (`pty.bhop`):** RAII `Pty.open(cols, rows)` (`openpty`) and
  `PtyChild.start(argv, cols, rows)` (`forkpty`) with timed `read`/`read_str`,
  `write`/`write_str`, `read_watch()` for `std/wait.WaitSet[T]`, `resize(cols, rows)`,
  `kill(sig)`, `try_wait`, and `wait`.

Run the file-permission and executable-mode tests as an ordinary user on Linux
or macOS with `python3 tests/run.py tests/packages/posix`.
