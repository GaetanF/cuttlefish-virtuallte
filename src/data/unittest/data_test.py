#!/usr/bin/python3 -I
"""Tests of cuttlefish-virtuallte-data: a fake UE on a real socket, a fake
ip(8) that keeps the kernel's state.

usage: data_test.py <cuttlefish-virtuallte-data>
"""

import importlib.machinery
import importlib.util
import json
import os
import socket
import sys
import tempfile
import threading
import unittest

PROGRAM = os.path.realpath(sys.argv.pop(1))
sys.dont_write_bytecode = True
loader = importlib.machinery.SourceFileLoader("data", PROGRAM)
data = importlib.util.module_from_spec(importlib.util.spec_from_loader("data", loader))
loader.exec_module(data)


def status(serial="S1", ipv4="10.45.0.2", state="active", **more):
    d = {"state": state, **more}
    if ipv4:
        d["ipv4"] = ipv4
    return {"modem": {"serial": serial}, "data": d}


class FakeUe:
    """VirtualLTE's control protocol v1, as far as the program uses it."""

    def __init__(self, path, first, prefix=b""):
        self.status, self.prefix, self.verbs, self.conns = first, prefix, [], []
        self.server = socket.socket(socket.AF_UNIX)
        self.server.bind(path)
        self.server.listen()
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            try:
                c, _ = self.server.accept()
            except OSError:
                return
            self.conns.append(c)
            threading.Thread(target=self.serve, args=(c,), daemon=True).start()

    def serve(self, c):
        c.sendall(b'{"event":"hello","proto":1}\n')
        for line in c.makefile("r"):
            ident, verb = line.split()
            self.verbs.append(verb)
            answer = json.dumps({"id": ident, "ok": True, "result": self.status}).encode()
            c.sendall(self.prefix + answer + b"\n")

    def event(self, raw):
        for c in self.conns:
            try:
                c.sendall(raw)
            except OSError:
                pass  # the program closed it: the UE was not the one it wanted

    def close(self):
        self.server.close()
        for c in self.conns:
            try:
                c.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            c.close()


class FakeIp:
    """Links, addresses, rules and tables; every change is in .changes."""

    def __init__(self, *devs):
        self.links = {d: {"mtu": 1500, "flags": [], "addrs": []} for d in devs}
        self.rules = [{"priority": 0, "src": "all", "table": "local"}]
        self.tables, self.changes, self.broken = {}, [], False

    def json(self, *a, check=True):
        if self.broken:
            raise data.Retry("ip is broken")
        if a[0] == "rule":
            return [dict(r) for r in self.rules]
        if a[0] == "route":
            return [dict(r) for r in self.tables.get(a[3], [])]
        link = self.links.get(a[3])
        if link is None:
            if check:
                raise data.Retry("no such device")
            return []
        return [{"mtu": link["mtu"], "flags": link["flags"], "addr_info": [
            {"family": "inet", "local": x.split("/")[0], "prefixlen": int(x.split("/")[1])}
            for x in link["addrs"]]}]

    def run(self, *a, check=True):
        if self.broken:
            raise data.Retry("ip is broken")
        self.changes.append(" ".join(a))
        k = a[:2]
        if k == ("link", "set"):
            self.links[a[3]].update(mtu=int(a[5]), flags=["UP"])
        elif k == ("addr", "add"):
            self.links[a[4]]["addrs"].append(a[2])
        elif k == ("addr", "del"):
            self.links[a[4]]["addrs"].remove(a[2])
        elif k == ("rule", "add"):
            self.rules.append({"priority": int(a[7]), "iif": a[3], "table": a[5]})
        elif k == ("rule", "del"):
            self.rules.remove({"priority": int(a[7]), "iif": a[3], "table": a[5]})
        elif k == ("route", "flush"):
            self.tables.pop(a[3], None)
        elif k == ("route", "replace") and a[2] == "unreachable":
            self.tables.setdefault(a[-1], []).append({"type": "unreachable", "dst": "default"})
        elif k == ("route", "replace"):
            t = [r for r in self.tables.get(a[-1], []) if r.get("type")]
            self.tables[a[-1]] = [{"dst": "default", "dev": a[4]}] + t
        elif k == ("route", "del"):
            self.tables[a[-1]] = [r for r in self.tables[a[-1]] if r.get("dev") != a[4]]
        else:
            raise AssertionError(f"unexpected ip {a}")

    def via(self, table="14601"):
        return [r.get("dev", r.get("type")) for r in self.tables.get(table, [])]


class DataTest(unittest.TestCase):
    def setUp(self):
        # Short: a UNIX socket path has 107 bytes at most.
        tmp = tempfile.TemporaryDirectory(dir="/tmp")
        self.addCleanup(tmp.cleanup)
        self.t = tmp.name
        for d in ("etc", "links", "run/ue1", "run/ue2", "dev"):
            os.makedirs(f"{self.t}/{d}")
        self.modem("S1", "cdc-wdm0", "wwan0")
        self.activate(1, "S1")
        for name, value in (("activated", lambda f=data.activated: f(f"{self.t}/etc")),
                            ("read_serial", lambda n, f=data.read_serial: f(n, f"{self.t}/etc")),
                            ("find_netdev", lambda s, f=data.find_netdev:
                                f(s, f"{self.t}/links/", f"{self.t}/sys")),
                            ("find_ue", lambda s, f=data.find_ue:
                                f(s, f"{self.t}/run/*/control.sock")),
                            ("log", lambda m: self.logs.append(m)),
                            ("ANSWER_S", 1), ("SEARCH_S", 0.1)):
            self.addCleanup(setattr, data, name, getattr(data, name))
            setattr(data, name, value)
        self.logs, self.ues = [], []
        self.ip = FakeIp("wwan0", "wwan1")
        self.service = data.Instance(1, data.Routing(1, self.ip))
        self.addCleanup(self.service.drop_ue)

    def modem(self, serial, node, *netdevs):
        link = f"{self.t}/links/{serial}"
        if os.path.lexists(link):
            os.unlink(link)
        os.symlink(f"{self.t}/dev/{node}", link)
        for d in netdevs:
            os.makedirs(f"{self.t}/sys/{node}/device/net/{d}")

    def activate(self, n, serial):
        with open(f"{self.t}/etc/instance-{n}.conf", "w") as f:
            f.write(f"# mbim_device=/no\nuser=a\nmbim_device={data.LINKS}{serial}\n")

    def ue(self, *a, name="ue1", **k):
        ue = FakeUe(f"{self.t}/run/{name}/control.sock", *a, **k)
        self.addCleanup(ue.close)
        self.ues.append(ue)
        return ue

    def test_connects_then_changes_nothing(self):
        self.ue(status())
        self.assertTrue(self.service.step())
        self.assertEqual(self.ip.links["wwan0"], {"mtu": 1500, "flags": ["UP"], "addrs": ["10.45.0.2/32"]})
        self.assertEqual(self.ip.via(), ["wwan0", "unreachable"])
        self.assertIn({"priority": 14601, "iif": "cvd-mtap-01", "table": "14601"}, self.ip.rules)
        n = len(self.ip.changes)
        self.service.step()
        self.assertEqual(len(self.ip.changes), n)
        self.assertEqual(self.logs, ["cvd-mtap-01 -> wwan0, 10.45.0.2, mtu 1500"])

    def test_new_address_and_mtu(self):
        ue = self.ue(status())
        self.service.step()
        ue.status = status(ipv4="10.45.0.9", mtu=1400)
        self.service.step()
        self.assertEqual(self.ip.links["wwan0"]["addrs"], ["10.45.0.9/32"])
        self.assertEqual(self.ip.links["wwan0"]["mtu"], 1400)

    def test_replaces_a_hand_made_address(self):
        self.ip.links["wwan0"]["addrs"] = ["10.45.0.2/24"]
        self.ue(status())
        self.service.step()
        self.assertEqual(self.ip.links["wwan0"]["addrs"], ["10.45.0.2/32"])

    def test_repairs_what_someone_removed(self):
        self.ue(status())
        self.service.step()
        self.ip.rules.pop()
        self.ip.tables.clear()
        self.ip.links["wwan0"]["addrs"].clear()
        self.service.step()
        self.assertEqual(self.ip.via(), ["wwan0", "unreachable"])
        self.assertEqual(len(self.ip.rules), 2)
        self.assertEqual(self.ip.links["wwan0"]["addrs"], ["10.45.0.2/32"])

    def test_no_session_is_unreachable(self):
        ue = self.ue(status())
        self.service.step()
        for s in (status(state="inactive", ipv4=None), status(state="active", ipv4=None),
                  status(ipv4="0.0.0.0"), status(ipv4="nonsense"), {"modem": {"serial": "S1"}}):
            ue.status = s
            self.service.step()
            self.assertEqual(self.ip.via(), ["unreachable"])
            self.assertEqual(self.ip.links["wwan0"]["addrs"], [])
            self.assertEqual(len(self.ip.rules), 2)
            self.assertIsNotNone(self.service.ue)

    def test_ue_stops_and_comes_back(self):
        ue = self.ue(status())
        self.service.step()
        ue.close()
        self.service.step()
        self.assertEqual(self.ip.via(), ["unreachable"])
        os.unlink(f"{self.t}/run/ue1/control.sock")
        self.ue(status(ipv4="10.45.0.7"))
        self.service.step()
        self.assertEqual(self.ip.links["wwan0"]["addrs"], ["10.45.0.7/32"])

    def test_interface_renamed_after_a_replug(self):
        self.ue(status())
        self.service.step()
        self.modem("S1", "cdc-wdm1", "wwan1")
        self.service.step()
        self.assertEqual(self.ip.via(), ["wwan1", "unreachable"])
        self.assertEqual(self.ip.links["wwan0"]["addrs"], [])
        self.assertEqual(self.ip.links["wwan1"]["addrs"], ["10.45.0.2/32"])

    def test_modem_absent(self):
        self.ue(status())
        os.unlink(f"{self.t}/links/S1")
        self.service.step()
        self.assertEqual(self.ip.via(), ["unreachable"])
        self.assertIn("no modem with serial S1", self.logs[-1])

    def test_picks_the_ue_by_its_serial(self):
        self.ue(status(serial="S2", ipv4="10.45.0.99"))
        self.ue(status(), name="ue2")
        self.service.step()
        self.assertEqual(self.ip.links["wwan0"]["addrs"], ["10.45.0.2/32"])

    def test_two_ues_with_the_serial_are_refused(self):
        self.ue(status())
        self.ue(status(), name="ue2")
        self.service.step()
        self.assertEqual(self.ip.via(), ["unreachable"])
        self.assertIn("2 UEs have the serial S1", self.logs[-1])

    def test_events_around_answers(self):
        event = b'{"event":"state","seq":1,"data":{}}\n'
        ue = self.ue(status(), prefix=event)
        self.service.step()
        self.service.step()
        r, w = os.pipe()
        self.addCleanup(os.close, r)
        self.addCleanup(os.close, w)
        # Half an event stays in the buffer; the next answer follows it.
        self.service.ue.buffer = event + event[:9]
        self.service.wait(r)
        self.assertEqual(self.service.ue.buffer, event[:9])
        ue.event(event[9:])
        self.service.step()
        self.assertEqual(self.ip.via(), ["wwan0", "unreachable"])

    def test_wait_returns_on_an_event(self):
        ue = self.ue(status())
        self.service.step()
        r, w = os.pipe()
        self.addCleanup(os.close, r)
        self.addCleanup(os.close, w)
        threading.Timer(0.1, ue.event, [b'{"event":"state"}\n']).start()
        start = data.time.monotonic()
        self.service.wait(r)
        self.assertLess(data.time.monotonic() - start, 5)

    def test_ip_failure_does_not_end_the_service(self):
        self.ue(status())
        self.ip.broken = True
        self.assertTrue(self.service.step())
        self.ip.broken = False
        self.service.step()
        self.assertEqual(self.ip.via(), ["wwan0", "unreachable"])

    def test_stop_takes_everything_away(self):
        self.ue(status())
        self.service.step()
        self.service.stop()
        self.assertEqual(self.ip.via(), [])
        self.assertEqual(len(self.ip.rules), 1)
        self.assertEqual(self.ip.links["wwan0"]["addrs"], [])

    def test_two_instances_do_not_touch_each_other(self):
        self.modem("S2", "cdc-wdm1", "wwan1")
        self.activate(2, "S2")
        self.ue(status())
        self.ue(status(serial="S2", ipv4="10.45.0.3"), name="ue2")
        other = data.Instance(2, data.Routing(2, self.ip))
        self.service.step()
        other.step()
        self.service.stop()
        self.assertEqual(self.ip.via("14602"), ["wwan1", "unreachable"])
        self.assertEqual(self.ip.links["wwan1"]["addrs"], ["10.45.0.3/32"])
        other.stop()

    def test_deactivated(self):
        os.unlink(f"{self.t}/etc/instance-1.conf")
        self.assertFalse(self.service.step())

    def test_activation_refused(self):
        path = f"{self.t}/etc/instance-1.conf"
        for text in ("user=a\n", "mbim_device=/dev/cdc-wdm0\n", f"mbim_device={data.LINKS}..\n",
                     f"mbim_device={data.LINKS}a/b\n", f"mbim_device={data.LINKS}a\n" * 2):
            with open(path, "w") as f:
                f.write(text)
            with self.assertRaises(data.Retry, msg=text):
                data.read_serial(1)
        os.unlink(path)
        os.symlink("/etc/passwd", path)
        with self.assertRaises(data.Retry):
            data.read_serial(1)

    def test_activated(self):
        for name in ("instance-2.conf", "instance-12.conf", "instance-0.conf", "instance-01.conf",
                     "instance-1.conf~", "instance-1000.conf", "README"):
            open(f"{self.t}/etc/{name}", "w").close()
        self.assertEqual(data.activated(), {1, 2, 12})

    def test_leftovers_of_other_instances(self):
        for n in (1, 2):
            data.Routing(n, self.ip).disconnect(None)
        self.ip.rules.append({"priority": 14603, "iif": "eth0", "table": "14603"})
        data.remove_leftovers({1}, self.ip)
        self.assertEqual([r["priority"] for r in self.ip.rules], [0, 14601, 14603])
        self.assertEqual((self.ip.via("14601"), self.ip.via("14602")), (["unreachable"], []))

    def eventually(self, what):
        end = data.time.monotonic() + 5
        while not what():
            self.assertLess(data.time.monotonic(), end, self.logs)
            data.time.sleep(0.02)

    def test_service_follows_the_activations(self):
        """Activated, deactivated and stopped, with a UE that never answers."""
        mute = socket.socket(socket.AF_UNIX)
        self.addCleanup(mute.close)
        os.makedirs(f"{self.t}/run/ue0")
        mute.bind(f"{self.t}/run/ue0/control.sock")
        mute.listen()
        self.ue(status())
        self.ue(status(serial="S2", ipv4="10.45.0.3"), name="ue2")
        self.modem("S2", "cdc-wdm1", "wwan1")
        r, w = os.pipe()
        self.addCleanup(os.close, r)
        self.addCleanup(os.close, w)
        stopping = threading.Event()
        service = data.Service(r, stopping, lambda n: data.Instance(n, data.Routing(n, self.ip)))

        def end():
            stopping.set()
            os.write(w, b"x")
            service.join()
        self.addCleanup(end)
        service.step()
        self.eventually(lambda: self.ip.via("14601") == ["wwan0", "unreachable"])
        self.assertEqual(self.ip.via("14602"), [])
        self.activate(2, "S2")
        service.step()
        self.eventually(lambda: self.ip.via("14602") == ["wwan1", "unreachable"])
        os.unlink(f"{self.t}/etc/instance-1.conf")
        for ue in self.ues:
            ue.event(b'{"event":"state"}\n')
        self.eventually(lambda: self.ip.via("14601") == [])
        self.assertEqual(self.ip.via("14602"), ["wwan1", "unreachable"])
        end()
        self.assertEqual((self.ip.via("14602"), len(self.ip.rules)), ([], 1))


if __name__ == "__main__":
    unittest.main()
