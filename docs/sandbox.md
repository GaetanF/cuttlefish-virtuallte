# The modem's sandbox

`modem_simulator` parses data from an external modem, so it restricts itself at
startup: Landlock limits the files it can open, a seccomp allow-list limits its
system calls, and `no_new_privs` prevents any gain of privileges. The official
`run_cvd` provides no sandbox for it.

The sandbox is on by default. If the kernel cannot provide it, the modem refuses
to start. Source: `src/sandbox/modem_sandbox.cpp`.

## What the modem can do

- **Read:** the instance configuration, the files of `etc/modem_simulator`,
  `/etc/timezone` and the CPU topology.
- **Read and write:** the instance directory, its two log files and its MBIM
  device.
- **Connect** to UNIX sockets.

Everything else is refused: other files (`EACCES`), network sockets, starting a
program or process, signalling another process, new executable memory, deleting
or renaming files. A system call outside the allow-list kills the modem with
`SIGSYS`.

## Requirements

| | Minimum | Debian 12 | Debian 13 |
|---|---|---|---|
| Landlock | ABI 1 (Linux 5.13), listed in `/sys/kernel/security/lsm` | ABI 2 | ABI 6 |
| seccomp | `KILL_PROCESS` (Linux 4.14) | yes | yes |

The code uses the rights that the running kernel supports, up to ABI 6. A `lsm=`
kernel parameter without `landlock` disables Landlock.

## Turning it off

For diagnosis only, activate the instance with `--sandbox=off`. This sets
`CFVL_MODEM_SANDBOX=off` in the modem's environment. Any other value of this
variable is an error.

The modem logs one line at startup, `Modem sandbox enabled: ...` or
`Modem sandbox disabled ...`. If the sandbox cannot be applied, it logs the
reason and exits with status 2.

## Diagnosing a SIGSYS

1. The launcher's log says that `modem_simulator` died from signal 31.
2. Find the system call number in the kernel's log:

   ```
   journalctl -k -g 'type=1326'
   ```

   `arch=c000003e` is x86_64 and `arch=c00000b7` is arm64.
3. Translate it, with the package `seccomp`:

   ```
   scmp_sys_resolver -a x86_64 <number>
   ```

4. Confirm with `--sandbox=off`.
5. If the call is legitimate, add it to `BuildSyscallPolicy()` with the
   narrowest argument check, and add a test that uses it.

A Landlock refusal does not kill the modem: the open fails with `EACCES` and is
usually logged.

## Changing the code

- **The sandbox must be applied while the process has one thread.** Landlock
  only covers the calling thread and those it creates later. In `main.cpp`, no
  thread may start before it.
- Anything opened after startup needs a Landlock rule. The host tools directory
  is a tree of links, so the rules name each file at its real location.
- Libraries change their system calls between versions. Run the sandbox tests on
  both Debian releases and natively on both architectures: seccomp is not
  reliable under emulation.
- `clone3` returns `ENOSYS` so that glibc uses `clone`, whose flags can be
  checked. `sched_getattr` returns `EPERM`, which GLib 2.74 handles.
- `sendmsg` is allowed only when stderr is the systemd journal, because GLib
  logs with it.

## Known limits

- The modem can connect to any UNIX socket its user can reach, including
  abstract ones, and can bind free abstract names. Landlock does not cover this
  up to ABI 6.
- It can see file names and metadata everywhere, but not contents.
- It sees the host's process ids. There is no resource limit.

## Tests

| Test | Checks |
|---|---|
| `sandbox_policy_test` | the rules and the validation of inputs |
| `sandbox_apply_test` | allowed and refused operations in a sandboxed process, with several Landlock ABIs |
| `sandbox_modem_test` | the real modem, sandboxed, with a simulated MBIM device |

They are skipped if the kernel lacks Landlock or seccomp, unless
`CFVL_SANDBOX_TESTS_REQUIRED=1`, which `scripts/test.sh` sets on a native
machine.
