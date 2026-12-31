# Known issues

## The modem's monitor socket is unreachable

A bug of Cuttlefish, present in 1.57.15 and 1.59.3 and kept as is. The modem
binds an abstract socket, `modem_simulator<host_id>`, with a padded name, while
Cuttlefish's own clients connect with the unpadded name and are refused.
Consequences:

- **Stop:** `run_cvd` cannot ask the modem to stop, and kills it after a delay.
  The modem does not save its state file, `modem_nvram.json`.
- **Calls and SMS between Cuttlefish instances**, using their port as the phone
  number, do not work. Calls and SMS through the mobile network are not affected.
- **`cvd_send_sms`** does not work.

The code is `Fd::SocketLocalServer` and `Fd::SocketLocalClient` in
`common/libs/fs/fd.cc`.

## The modem does not reconnect to its device

When the UE restarts, its USB device is recreated but the modem keeps the old
one. Stop the instance before restarting the UE, or stop and start it afterwards.

## STOP may be answered before the device is closed

If the modem receives `STOP` while it handles an MBIM event, it may answer and
exit before it has sent `MBIM_CLOSE`. The cause is `MbimBackend::Shutdown()`,
which detaches its thread when it is called from that same thread.

There is no effect in normal use, since `STOP` never reaches the modem (first
issue). In the tests, `RespondingMbimModemDrivesTheCallAudioState` in
`sandbox_modem_test` may fail occasionally because of it.
