# The modem's sandbox

The modem (`modem_simulator`) sandboxes itself at startup. It uses Landlock
for the filesystem and a seccomp-bpf allow-list for system calls, and it sets
`PR_SET_NO_NEW_PRIVS`. The sandbox is on by default. If the kernel cannot
provide it, the modem refuses to start. Code: `src/sandbox/modem_sandbox.{h,cpp}`
and the call in `src/modem/main.cpp`.

Cuttlefish's own process sandbox (`process_sandboxer`, built on sandbox2) is
never started by the official `cvd`/`run_cvd` flow, so the modem must protect
itself. The allow-list below comes from the modem's sandbox2 policy
(`patches/reference/process_sandboxer.diff`,
`policies/modem_simulator.cpp`). It was then checked against what the modem
actually does, by tracing it.

## Guarantees

Once sandboxed, the modem process and every thread it starts:

- **opens only these files:**
  - the Cuttlefish config file, read-only;
  - the files under `<host artifacts>/etc/modem_simulator`, read-only;
  - `/etc/timezone`, read-only;
  - the instance directory: read, write, create and truncate regular files
    (no listing);
  - its two log files, write;
  - the MBIM node, read and write, with device ioctls;
  - the CPU topology (the files under `/sys/devices/system/cpu`,
    `/proc/cpuinfo` and `/proc/stat`), read-only.

  Any other open fails with `EACCES`.
- **makes only the system calls of the allow-list.** Any other system call
  kills the whole process with `SIGSYS`. So does a system call made through
  another architecture's calling convention, for example an i386 call on
  x86_64.
- **creates no process and runs no program:** `fork`, `vfork`, `execve` and
  `execveat` are not allowed, and `clone` is allowed for threads only.
- **creates only UNIX sockets:** no IP, netlink, packet or vsock socket. The
  inherited vsock channels can still be accepted.
- **maps no new executable memory.**
- **signals no other process.** `kill` is not allowed, and `tgkill` only
  targets the modem itself. That is how `abort()` reaches the modem.
- **cannot gain privileges.** `no_new_privs` is set, and `setuid` and
  `capset` are not allowed.
- **cannot remove a file, make a directory, rename, link or change modes or
  owners:** those system calls are not allowed.
- **cannot truncate except through a write open.** `truncate` and
  `ftruncate` are not allowed. `O_TRUNC` is accepted only together with
  `O_WRONLY` or `O_RDWR`, and Landlock then checks the write right.
- **issues only two ioctls, on any descriptor:** `TCGETS` and
  `IOCTL_WDM_MAX_COMMAND`.

## When it is applied

Landlock (on these kernels) and `no_new_privs` apply to the calling thread
and to the threads it creates afterwards. Threads that already run are not
covered. The modem therefore applies the sandbox while it still has a single
thread, and refuses to start if it has more than one.

The order in `main.cpp`:

1. Read the flags and the config file, and open the two log files.
2. Validate the inputs: the call audio state socket, then the MBIM device.
3. Read `CFVL_MODEM_SANDBOX`.
4. Apply the sandbox, or log that it is disabled.
5. Everything else runs sandboxed: the MBIM backend and its GLib threads,
   the nvram load, the services (SIM profile, operator list, timezone), the
   channel monitors, the monitor socket, then the server loop.

Accesses after step 4, and why they are allowed:

| Access | When | Allowed by |
|---|---|---|
| MBIM node: `open(O_RDWR\|O_EXCL\|O_NONBLOCK\|O_NOCTTY)`, `IOCTL_WDM_MAX_COMMAND`, read, write, `ppoll`, `eventfd2` | The first open happens on the backend thread, after the sandbox. The modem never reopens the node: when the device is lost or the open times out, the radio stays unavailable until the modem restarts. | Landlock rule on the node; seccomp ioctl list |
| MBIM sysfs descriptors (`/sys/class/usbmisc/<node>/device/...`) | Only when `IOCTL_WDM_MAX_COMMAND` fails. The open is denied; libmbim logs a GLib warning ("couldn't read descriptors file") or, for a node without a sysfs entry, a debug line, and uses its default size, as it did when sandbox2 did not mount `/sys`. | Denied (`EACCES`), as sandbox2 denied it (`ENOENT`); the warning goes through GLib's log writer (next row) |
| GLib, GObject and libmbim messages: `g_message`, `g_warning`, `g_critical` (failed `g_return_if_fail`), libmbim's warnings ("discarding N bytes in stream as message validation fails", "error reading from the IOChannel", the MBIMEx parsing warnings) | Whenever one of these libraries logs above debug level. The modem installs no GLib log handler: GLib's default writer runs. On its first message it calls `getpeername` on stderr to tell whether stderr is the systemd journal. If it is, each message goes to `/run/systemd/journal/socket` with `sendmsg` on a `socket(AF_UNIX, SOCK_DGRAM)`; otherwise it is written to stderr, after `TCGETS` (colour) and the conversion to the locale's character set. | seccomp: `getpeername`; `sendmsg` only when stderr is the journal when the sandbox is applied (the same check as GLib's, `FdIsJournal`; stderr cannot change afterwards, as `dup2` and `dup3` are not allowed). Same output as without the sandbox, on stderr and in the journal (both checked). |
| Character set conversion data (`/usr/lib/<arch>/gconv/gconv-modules*`) | GLib's first message to stderr: the modem never calls `setlocale`, so it runs in the C locale, whose conversion from UTF-8 is built into the C library. The configuration file is not needed. | Denied (`EACCES`); the output is the same |
| GIO modules (`/usr/lib/<arch>/gio/modules`) | The first GLib file object. GLib skips the directory when it cannot open it. | Denied, as with sandbox2 |
| Call audio state socket: `socket(AF_UNIX)`, `connect`, `sendto`, `close` | At startup, then on every reconnect, for the whole life of the process (`docs/call-audio-state.md`) | seccomp. Landlock does not mediate `connect()` to a pathname socket (see the gaps), so no rule is needed. |
| `modem_nvram.json`, `iccprofile_for_sim<N>.xml`: `open(O_WRONLY\|O_CREAT\|O_TRUNC)` | On STOP, and on SIM changes | Instance directory rule (write, create, truncate) |
| `iccprofile_for_sim<N>.xml` read, `numeric_operator.xml` read | SIM and network services at startup. The file is in the instance directory or `etc/modem_simulator/files`. | Instance directory rule; one rule per shipped file, at its link target |
| `/etc/timezone` | MiscService at startup | Its own rule (if it exists) |
| Log files | Opened before the sandbox, written to after. There is no rotation: the files are opened once, in append mode. | Already open (Landlock checks at open time); write rule as well |
| Monitor socket (abstract `modem_simulator<id>`): `socket`, `setsockopt(SO_REUSEADDR)`, `bind`, `listen`, `accept` | Last step of startup, then the STOP and remote-call requests | seccomp. Abstract sockets have no filesystem part. |
| Remote call to another instance (abstract `modem_simulator<port>`): `socket`, `fcntl(F_GETFL/F_SETFL)`, non-blocking `connect`, `pselect6`, `getsockopt(SO_ERROR)`, `write`; on the other modem `accept`, `read`, `write` | On a call or SMS to a number that is another instance's port (6520 to 6527). The connect is refused, sandbox or not: the client connects with the name's own length (`Fd::SocketLocalClient`), the server bound it padded to the whole `sun_path` (`Fd::SocketLocalServer`). The dial ends in `+CME ERROR: 30` and the SMS is reported sent, as without the sandbox. | seccomp |
| `std::this_thread::sleep_for` (call and SMS paths) | | `clock_nanosleep` |
| `absl::Mutex` under contention (the log sinks) | Any contended lock; on a single CPU, the first contended wait | `sched_yield` |
| `time()` | Every modem log line (tee_logging). The C library answers from the vDSO; on x86_64 it falls back to the `time` system call when the kernel has no vDSO (`vdso=0`). | `time` where it exists |
| `realpath(".")` | Every `instance_dir()` call when the config's `root_dir` is relative | `getcwd`; the resolved path stays under the Landlock rules |

The host artifacts directory can be a tree of symbolic links, as the
cuttlefish-virtuallte farm builds it. The rules for `etc/modem_simulator` are
therefore built per file: each file is resolved and allowed at its target.
The directory of links is not opened as a whole. Files added to it after
startup are not readable.

## Inputs and startup validation

These checks run only when the sandbox is enabled, after the modem's own
input checks. Each failure logs an explicit message, and the modem exits
with status 2.

| Input | Check |
|---|---|
| `MODEM_MBIM_DEVICE` | The path is canonical and absolute: no `//`, `.` or `..`, and no trailing `/`. It is not under `/proc` or `/sys`. It is an existing character device. |
| `MODEM_CALL_AUDIO_STATE_SOCKET` | The path is canonical and absolute, not under `/proc`, `/sys` or `/dev`, and not directly in `/`, `/tmp`, `/run`, `/var/run`, `/var/tmp`, `/dev/shm` or `/dev`. Its directory exists, is reached without any symbolic link (the path is its own canonical form, every component included), is owned by the modem's user and is not writable by others: whoever can create entries there could put a listener of their own at the socket's path, which the modem would trust. The socket itself may not exist yet, because the frontend can start later. A directory shared by several instances or users, such as `/run/cuttlefish-virtuallte/` itself, does not pass when another user owns it or others can write to it; each instance then needs a directory of its own (for example `/run/cuttlefish-virtuallte/instance-<N>/`, owned by the modem's user). The patched webRTC, which listens there, also refuses a directory its group can write to, so mode 0700 suits both (`docs/webrtc-patch.md`). |
| Instance directory | An existing absolute directory. Resolved, it is not one of the shared directories above. |
| Config file | An existing regular file. |
| `CFVL_MODEM_SANDBOX` | Unset, or `off`. |
| Threads | Exactly one when the sandbox is applied. |

The modem never uses `MODEM_AUDIO_SOCKET`. That variable is the WebRTC
frontend's input for the call audio stream. The modem does not create,
listen on or connect to that socket, so the sandbox gives it no access.

## Landlock

Landlock is used through its system calls and the kernel's uapi header
(`linux/landlock.h`). No library is involved. The rights that newer ABIs
add are defined in `modem_sandbox.cpp`, because Debian 12's header (linux
6.1) lacks them.

The ruleset handles every filesystem right of the running ABI. A right that
is handled but not granted is denied:

| ABI | Handled | Added by this ABI |
|---|---|---|
| 1 | filesystem rights 0 to 12 | execute, read, write, read dir, remove, make (char, dir, reg, sock, fifo, block, sym) |
| 2 | + `REFER` | linking or renaming into another directory: always denied here |
| 3 | + `TRUNCATE` | truncation is checked by Landlock as well as by seccomp |
| 4 | + network: `BIND_TCP`, `CONNECT_TCP` | no TCP; seccomp forbids non-UNIX sockets anyway |
| 5 | + `IOCTL_DEV` | device ioctls only on the MBIM node; seccomp limits the requests anyway |
| 6 | + scope `SIGNAL` | no signal outside the sandbox; seccomp forbids `kill` anyway |

The abstract UNIX socket scope (ABI 6) is not used. The monitor socket, and
calls between instances, are abstract sockets in the host's network
namespace, as without the sandbox. A client that connects with the name
padded to the whole `sun_path`, as the modem binds it, reaches the monitor
socket (the tests' STOP does). run_cvd's own STOP (`StopModemSimulator`) and
the remote calls connect with the name's own length (`Fd::SocketLocalClient`)
and are refused, in Cuttlefish v1.57.15 as here: run_cvd then falls back to
`SIGKILL`, so the modem saves no nvram on a run_cvd stop, and `cvd_send_sms`
cannot inject an SMS (`docs/known-upstream-issues.md`). Scoping the modem
would change what reaches it and what it reaches, so it is left as upstream.

The rules, with the rights granted (masked by the ABI):

| Path | Rights | Required |
|---|---|---|
| config file | read | yes |
| instance directory (beneath) | read, write, make regular file, truncate (no read dir: nothing lists it, and `getdents64` is not allowed) | yes |
| launcher and modem log files | write | no |
| each file under `<host artifacts>/etc/modem_simulator`, at its target | read | no |
| `/etc/timezone` | read | no |
| MBIM node | read, write, device ioctl | yes, when `MODEM_MBIM_DEVICE` is set |
| `/sys/devices/system/cpu` (beneath) | read (files such as `possible` and `online`) | no |
| `/proc/cpuinfo`, `/proc/stat` | read | no |

A required path that cannot be opened stops the modem. An optional path that
does not exist is skipped.

## seccomp

The filter is built with libseccomp. Debian's `libseccomp2` is a runtime
dependency of the binary. Default action: `SCMP_ACT_KILL_PROCESS`. The kernel
logs it (see "How to diagnose a SIGSYS kill in the lab"). Bad-architecture action:
`SCMP_ACT_KILL_PROCESS`. The filter is loaded with thread synchronisation
(`SCMP_FLTATR_CTL_TSYNC`).

Allowed (`modem_sandbox.cpp`, `BuildSyscallPolicy`):

| Group | System calls | Arguments |
|---|---|---|
| Files | `read`, `readv`, `pread64`, `preadv`, `write`, `writev`, `pwrite64`, `pwritev`, `close`, `lseek`, `fstat`, `newfstatat`, `statx`, `fstatfs`, `statfs`, `faccessat`, `faccessat2`, `readlinkat` (+ `stat`, `lstat`, `access`, `readlink` where they exist) | |
| Open | `openat` (+ `open`, `creat` where they exist) | `O_TRUNC` only with `O_WRONLY` or `O_RDWR` |
| fcntl | `fcntl` | `F_GETFD`, `F_SETFD`, `F_GETFL`, `F_SETFL`, `F_GETLK`, `F_SETLK`, `F_SETLKW`, `F_DUPFD`, `F_DUPFD_CLOEXEC` |
| ioctl | `ioctl` | `TCGETS`, `IOCTL_WDM_MAX_COMMAND`, compared on 32 bits |
| Memory | `brk`, `munmap`, `mremap`, `madvise`; `mmap`, `mprotect` | `mmap`/`mprotect`: no `PROT_EXEC` |
| Threads | `clone`; `clone3` returns `ENOSYS` (glibc then uses `clone`); `set_robust_list`, `rseq`, `set_tid_address`, `gettid`, `getpid`, `getppid`, `sched_getaffinity`, `getcpu`, `membarrier`, `exit`, `exit_group`; `sched_yield` (`absl::Mutex`) | `clone`: `CLONE_THREAD` set |
| futex | `futex` | `FUTEX_WAIT`, `FUTEX_WAKE`, `FUTEX_WAIT_BITSET`, `FUTEX_WAKE_BITSET` (private or not, any clock) |
| prctl | `prctl` | `PR_SET_NAME`, `PR_GET_NAME` (GLib names its threads) |
| Scheduling | `sched_getattr` returns `EPERM`; `sched_setattr` is not allowed | GLib 2.74 (Debian 12) copies a thread's scheduling attributes to a new pool thread, setting them by tid, which a filter cannot tell from another process's. When the read fails it starts pool threads from a spawner thread instead, as GLib 2.84 always does, and logs only at debug level. |
| Limits | `prlimit64` | read only (no new limit) |
| Signals | `rt_sigaction`, `rt_sigreturn`, `rt_sigprocmask`, `sigaltstack`, `restart_syscall`; `tgkill` | `tgkill`: own process only |
| Time | `clock_gettime`, `clock_getres`, `gettimeofday`, `nanosleep`, `clock_nanosleep` (+ `time` where it exists) | |
| Random | `getrandom` | flags `0` or `GRND_NONBLOCK` |
| Event loops | `eventfd2`, `pipe2`, `ppoll`, `pselect6` (+ `eventfd`, `pipe`, `poll`, `select` where they exist) | |
| Sockets | `socket`; `bind`, `listen`, `accept`, `accept4`, `connect`, `sendto`; `setsockopt`; `getsockopt`; `getpeername`; `sendmsg` when stderr is the journal (GLib's log writer) | `socket`: `AF_UNIX`; `setsockopt`: `SOL_SOCKET`/`SO_REUSEADDR`; `getsockopt`: `SOL_SOCKET`/`SO_ERROR`. `getpeername` and `sendmsg` take a descriptor, and `sendmsg`'s ancillary data sits behind a pointer, so neither can be narrowed by its arguments; only UNIX sockets can be created. `sendmsg` is in the filter only when, at startup, stderr's peer is a path under `/run/systemd/journal/` or `/run/systemd/journal.`, as GLib decides. |
| System | `uname`; `getcwd` (a relative `root_dir`) | |

The legacy calls in parentheses exist on x86_64 but not on arm64. They are
optional rules, skipped where the architecture lacks them. Every other rule
must resolve, or the modem refuses to start.

x86_64 audit (amd64 libraries of Debian 12 and 13: glibc 2.36 and 2.41, GLib
2.74 and 2.84, libmbim 1.28 and 1.32, and the other libraries the modem
links): every direct system call in their machine code was listed, with its
function, and compared with the allow-list. The x86_64-only calls reachable
from the functions the modem and its libraries import are `stat`, `lstat`,
`access`, `readlink`, `poll` (glibc 2.36), the `time` fallback and `clone`
(after `clone3`), all allowed above, as are `open`, `creat`, `pipe`,
`select` and `eventfd`. The other x86_64-only calls found (`mkdir`,
`unlink`, `rename`, `rmdir`, `chmod`, `chown`, `lchown`, `link`, `symlink`,
`dup2`, `alarm`, `epoll_wait`, `inotify_init`, `vfork`) stay denied: their
arm64 counterparts (`mkdirat`, `unlinkat`, `renameat`, `dup3`, `setitimer`,
`epoll_pwait`, `inotify_init1`, `clone` without `CLONE_THREAD`, ...) are
denied too, and the arm64 runs show that the modem never reaches them once
sandboxed. abseil's direct `syscall()` uses (`futex`, `gettid`, `getcpu`, `mmap`,
`munmap`, `rt_sigprocmask`, `write`) have the same names on both
architectures.

## From sandbox2 to Landlock and seccomp

sandbox2 (sandboxed-api at the commit Cuttlefish v1.57.15 pins, c520612)
starts the modem in new user, mount, PID, IPC, UTS and network namespaces,
with a read-only tmpfs root that holds only the listed files. It also
applies a seccomp policy, enforced by its monitor, and default resource
limits.

| sandbox2 mechanism | What it guaranteed for the modem | Here | Status |
|---|---|---|---|
| Mount namespace, tmpfs root, `AddFile`/`AddDirectory` | Only the listed files exist: config, `etc/modem_simulator`, log dir and runtime dir (read-write), MBIM node, libraries | Landlock: only the listed files open. The instance directory covers sandbox2's runtime and log directories (both are the instance directory in Cuttlefish). | Kept for opens. **Gap:** the rest of the filesystem is still visible to `stat`, `readlink`, `access` and path traversal (names and metadata, not contents). A denied open returns `EACCES` rather than `ENOENT`. |
| Libraries mounted (`AddLibrariesForBinary`) | Dynamic loading limited to the binary's libraries | Libraries are loaded before the sandbox. Afterwards no new executable mapping is possible, and other library files cannot be opened. | Kept, and stricter: sandbox2 allowed exec mappings. |
| User namespace | Capabilities only inside the namespace; host uid mapped | `no_new_privs`. No `setuid`, `capset`, `unshare`, `setns`, `mount` or `chroot`. The modem keeps its uid, as it already runs unprivileged under run_cvd. | Kept for privilege gain. If the modem were started as root, it would keep root's file access within the Landlock rules. |
| PID namespace | Other processes invisible and unreachable | No `kill`, `tgkill` to itself only, no `ptrace` or `process_vm_*`, and `/proc` is not readable apart from two files. Landlock signal scope from ABI 6. | Kept for signals and memory access. **Gap:** real pids, and other processes' `/proc` entries as names. |
| Network namespace | No network interface; abstract UNIX names private | `socket()` limited to `AF_UNIX`; Landlock TCP rights from ABI 4. | Kept for IP. **Not kept, on purpose:** the abstract namespace is the host's, so that what reaches the modem's monitor socket without a sandbox still does (see the Landlock section for run_cvd's STOP, which never connects). Under sandbox2 the private namespace cut off STOP and incoming calls from other instances, and an outgoing call or SMS to another instance was a seccomp violation that killed the modem: sandbox2's policy never allowed `connect`. **Gaps:** `connect()` to any pathname UNIX socket the user can reach, and `bind` of any abstract name, see below. |
| IPC namespace | SysV IPC private | `shmget`, `msgget`, `semget` and `mq_open` are not allowed. | Kept. |
| UTS namespace | Hostname `sandbox2` | `uname` allowed; the modem does not use the hostname. | Not needed. |
| Policy: `BaselinePolicy` and `ModemSimulatorPolicy` | Allow-list; violations kill the process | The allow-list above. Each group maps to a sandbox2 helper: `AllowRead`/`AllowWrite`/`AllowOpen`/`AllowStat` (files), `AllowSafeFcntl`, `AllowTCGETS` and the `TCGETS`/`IOCTL_WDM_MAX_COMMAND` ioctl rule, `AllowSystemMalloc` and the mmap rules (memory), `AllowRestartableSequences`/`AllowStaticStartup` (rseq, futex, rlimit, signals), `AllowHandleSignals`, `AllowPipe`, `AllowSelect`, `AllowPoll`, `AllowEventFd`, `AllowGetPIDs`, `AllowGetRandom`, `AllowExit`, `AllowReadlink`, `socket(AF_UNIX)`, `setsockopt(SOL_SOCKET, SO_REUSEADDR)`, `accept`, `bind`, `listen`, `clone`. | Kept. Added, as the modem needs them (seen in traces or code): `connect`, `sendto`, `getsockopt(SO_ERROR)` (call audio state socket, remote calls), `accept4`, `clock_nanosleep`/`nanosleep` (`sleep_for`), `madvise`/`mremap` (glibc malloc), `statx`/`faccessat2` (GLib), `prctl(PR_SET_NAME)` (GLib thread names), `getpeername`/`sendmsg` (GLib's log writer), `sched_yield` (`absl::Mutex`), `getcwd` (a relative `root_dir`), `time` (x86_64 without vDSO), `FUTEX_WAKE_BITSET`, `uname`, `clone3` answered with `ENOSYS`, and `sched_getattr` answered with `EPERM` (GLib 2.74). Stricter: `clone` limited to threads, `tgkill` to the modem itself, no executable mappings, `O_TRUNC` only with write access. |
| `ptrace` and `bpf` always denied | | Not allowed | Kept. |
| Resource limits (sandbox2 defaults: 1024 files, no core dump, 8 GiB file size; Cuttlefish lifts the CPU and wall-time limits) | | Not set. `prlimit64` can only read. | **Not kept.** These are not isolation guarantees. |
| Descriptors limited to the mapped ones | | The modem inherits what run_cvd passes, as without a sandbox. | Same as the official flow. |

### Gaps

- **Pathname UNIX sockets.** Landlock up to ABI 6 does not mediate
  `connect()` to a pathname socket. The modem can therefore connect to any
  UNIX socket its user can reach through file permissions, for example a
  session bus. With sandbox2, those paths did not exist in its mount view.
  `sandbox_apply_test` shows this gap
  (`ConnectingToOtherUnixSocketsIsNotRestricted`). The modem's own code only
  connects to the call audio state socket and to abstract sockets.
- **Filesystem metadata.** `stat` and `readlink` work on every path, and
  directories can be traversed. Contents stay unreadable.
- **Shared abstract socket namespace** (see above), kept as without a
  sandbox. A compromised modem can `connect` to any abstract socket of the
  host's network namespace, and `bind` any abstract name not yet bound:
  another instance's `modem_simulator<id>` before that modem starts, or any
  other Cuttlefish abstract name. It could then intercept STOP or remote-call
  traffic meant for that name, or deny those services.
- **Descriptor passing, under the journal only.** When stderr is the
  journal, `sendmsg` is allowed (GLib's journal writer needs it). `sendto`
  was already unrestricted, so data could already reach any UNIX socket peer
  the modem can reach; what `sendmsg` adds is ancillary data: passing the
  modem's open descriptors (`SCM_RIGHTS`, for example its MBIM node or
  instance directory files) and credentials. When stderr is a pipe or a
  file, as in the usual run_cvd launch, `sendmsg` stays denied.
- **Process visibility.** There is no PID namespace: real pids are visible,
  and so are the names of other processes' `/proc` entries.
- **Resource limits** are not set.
- **ABI 1 and 2 (Linux 5.13 to 6.1):** Landlock does not check truncation or
  device ioctls. The seccomp rules on `O_TRUNC`, `truncate` and `ioctl` close
  both, for every file and descriptor.

## Kernel requirements

| Need | Version | Debian 12 (6.1) | Debian 13 (6.12) |
|---|---|---|---|
| Landlock, minimum ABI 1 | Linux 5.13 | ABI 2 | ABI 6 |
| Landlock enabled at boot | `CONFIG_SECURITY_LANDLOCK=y` and `landlock` in the active LSM list | both by default (`CONFIG_LSM="landlock,lockdown,yama,..."`) | both by default |
| seccomp filter with `KILL_PROCESS` | Linux 4.14, `CONFIG_SECCOMP_FILTER`, libseccomp API level 3 | yes (libseccomp 2.5.4) | yes (libseccomp 2.6.0) |

amd64 sandbox: verified on native amd64 only — pending. seccomp does not
apply faithfully under qemu-user or Rosetta emulation, so the sandbox tests
prove nothing in an amd64 container on an arm64 host. On a native amd64 host
`scripts/test.sh` makes them fail, not skip, when Landlock or seccomp is
missing. Until they have run there, amd64 rests on the x86_64 audit above.

Landlock ABI by kernel: 5.13 → 1, 5.19 → 2, 6.2 → 3, 6.7 → 4, 6.10 → 5,
6.12 → 6. The sandbox handles everything up to ABI 6. Newer kernels report a
higher ABI; the rights it adds are not handled, so they stay allowed. The
running ABI is logged at startup.

Debian's kernels: `debian/config/config` of the kernel-team packaging,
branches `debian/6.1/bookworm` and `debian/6.12/trixie`. Both set
`CONFIG_SECURITY_LANDLOCK=y`, and both put `landlock` first in `CONFIG_LSM`
(Debian bug #999551). A boot `lsm=` parameter that leaves out `landlock`
disables it.

## Disabling the sandbox

`CFVL_MODEM_SANDBOX=off` in the modem's environment disables the whole
sandbox. The cuttlefish-virtuallte dispatcher sets it from the instance's
activation file (`sandbox=off`, [activation.md](activation.md)). The modem then logs one warning:

```
Modem sandbox disabled (CFVL_MODEM_SANDBOX=off): no Landlock, seccomp or no_new_privs restriction
```

Unset means enabled. Any other value, including `on` and the empty string,
is an error: the modem exits with status 2 and names the variable.

## Startup messages

Enabled, on success (one line):

```
Modem sandbox enabled: Landlock ABI 10 (12 paths), seccomp allow-list (84 rules; any other system call kills the process), no_new_privs
```

(arm64, from a test run on a kernel with ABI 10.) The counts vary: the paths
depend on the inputs, and the rules on the architecture's legacy calls and
on stderr (one more, `sendmsg`, when stderr is the journal).

Failures (exit status 2), each followed by
`Set CFVL_MODEM_SANDBOX=off to run the modem without its sandbox.`:

- `sandbox: the kernel does not support Landlock (CONFIG_SECURITY_LANDLOCK); ...`
- `sandbox: Landlock is built into the kernel but not enabled; add landlock to the lsm= kernel parameter`
- `sandbox: Landlock ABI <n> is older than the minimum 1`
- `sandbox: seccomp cannot kill the process (libseccomp API level <n>, ...)`
- `sandbox: the process must have one thread when it is sandboxed, it has <n>`
- `sandbox: cannot open <path>: <error>` (a required path)

## How to diagnose a SIGSYS kill in the lab

The default action stays `SCMP_ACT_KILL_PROCESS`: a system call outside the
allow-list kills the modem at once with `SIGSYS` (signal 31), before it can
log anything. A modem that carries on after an unexpected call would leave
the sandbox's guarantees untested; a kill is visible and points at the call.

1. run_cvd's process monitor reports that `modem_simulator` died from signal
   31. The modem's last log lines (`modem_simulator.log`, `launcher.log`)
   show what it was doing.
2. The kernel logs the kill: `KILL_PROCESS` is logged by default
   (`/proc/sys/kernel/seccomp/actions_logged`). Look for the audit line with
   `dmesg | grep 'type=1326'`, `journalctl -k -g 'type=1326'`, or in
   `/var/log/audit/audit.log` when auditd runs:

   ```
   audit: type=1326 audit(...): auid=... uid=... pid=... comm="modem_simulator" exe=".../modem_simulator" sig=31 arch=c00000b7 syscall=<nr> compat=0 ip=... code=0x80000000
   ```

3. Translate the number for the architecture of that line (`arch=c00000b7`
   is aarch64, `c000003e` is x86_64): `scmp_sys_resolver -a aarch64 <nr>`
   (package `seccomp`), or `ausyscall aarch64 <nr>` (package `auditd`).
4. Confirm: set `CFVL_MODEM_SANDBOX=off` for that instance and repeat what
   killed it. The modem logs one warning that the sandbox is disabled, and
   should now survive. If it still dies, the sandbox is not the cause.
5. If the call is legitimate, add it to `BuildSyscallPolicy`, with the
   narrowest argument rule, and a test that reaches it in
   `sandbox_modem_test` or through `sandbox_probe`. Then turn the sandbox
   back on.

A Landlock denial does not kill. The open fails with `EACCES`, and the modem
handles it as it handles any open error. Usually that means a log line
naming the file.

## Tests

| Test | What it shows |
|---|---|
| `sandbox_policy_test` | `CFVL_MODEM_SANDBOX` parsing; the startup validation; the rules (expected paths and rights, link targets for the etc files, nothing broader); the handled rights per ABI; the syscall list (expected calls, `TCGETS` and `IOCTL_WDM_MAX_COMMAND`, argument rules, calls that must stay out); libseccomp accepts the policy. |
| `sandbox_apply_test` | Uses the `sandbox_probe` helper, at the kernel's Landlock ABI and at ABIs 6 and 2. A write outside the instance fails with `EACCES` (the same write succeeds unsandboxed). The config is read-only, and the instance directory writable. A character device standing in for MBIM opens read-write, and other devices are denied. The call audio state socket connects. The remote-call client (`socket`, non-blocking `connect`, `select`, `SO_ERROR`, `write` on an abstract name) and the other modem's side (`bind` of the padded abstract name, `accept`, `read`, `write`) work. GLib's `g_message`, `g_warning` and a failed `g_return_val_if_fail` are printed and the process carries on. `getcwd` and `sched_yield` work. Forbidden calls (`socket(AF_INET)`, `ptrace`, `fork`, `execve`, an executable mapping, `kill`, a read-only `O_TRUNC` open, `unlink`, `mkdir`) end in `SIGSYS`, and `abort()` still ends in `SIGABRT`. A second thread is refused. The pathname-socket gap is shown too. |
| `sandbox_modem_test` | The real binary, sandboxed: call audio state, `AT+CIMI` (SIM profile), `AT+COPS=?` (operator list), STOP with the nvram save. MBIM on a pseudo-terminal: the open message arrives; a responding modem (open, radio, registration, packet service, device services, voice capabilities) whose voice `CALL_LIST` indication with an active call makes the modem send "audio required" on the call audio state socket, then STOP closes the device with `MBIM_CLOSE`; a malformed open answer makes libmbim log its "discarding 12 bytes" GLib warning and the modem keeps running. 15 s with an MBIM node that never answers, the call audio state connection dropped and re-made, and AT traffic. Two modems (ports 6526 and 6527): a call and an SMS from one to the other give the same results sandboxed and unsandboxed (the caller logs "Failed to connect to remote cuttlefish: 6527"); a remote call sent to the second modem's monitor socket with the padded name makes it ring and list the incoming call; both modems survive. A config with a relative `root_dir` runs sandboxed. `off` runs unsandboxed with one warning. Invalid values and inputs are refused. |

The apply and modem tests skip, with the reason, when the kernel has no
Landlock or the process cannot load a seccomp filter. Some container
runtimes block nested seccomp. With `CFVL_SANDBOX_TESTS_REQUIRED=1` they fail
instead; `scripts/test.sh` sets it when the container's architecture is the
Docker daemon's own (no emulation). `docs/building.md` records where they
ran. amd64 sandbox: verified on native amd64 only — pending.

The journal path of GLib's log writer (stderr connected to
`/run/systemd/journal/stdout`) needs root to set up and is not in the
suites. It was checked by hand, in a root container on Debian 13 arm64:
the probe's three messages reached `/run/systemd/journal/socket` sandboxed
(at the kernel's ABI and at ABI 2) as unsandboxed, the journal being
detected through stderr's peer; with the detection overridden to "not the
journal" (`sandbox_probe --journal=no`), `sendmsg` is left out and the probe
was killed. In the suites, `SendmsgOnlyWhenStderrIsTheJournal` (policy and
apply tests) checks both cases with that override, and
`OnlyAJournalPeerIsTheJournal` the detection on a pipe and on another UNIX
socket.
