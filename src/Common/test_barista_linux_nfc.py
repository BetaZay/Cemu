"""Run the Linux NFC client against a mock Barista on an isolated D-Bus."""

import os
from pathlib import Path
import subprocess
import sys
import time

import dbus
import dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib


SERVICE = "org.barista.Service1"
PATH = "/org/barista/Service1"


class Barista(dbus.service.Object):
    def __init__(self, bus, name, scenario):
        super().__init__(name, PATH)
        self.scenario = scenario
        self.owner = "another client" if scenario == "foreign" else None
        self.started = []
        self.scanned = []
        self.cancelled = []
        self.lost_owner = False
        self.pending = False
        self.writes = 0
        self.write_polls = 0
        self.generation = 0xffffffff  # The first successful scan also tests wraparound.
        self.pages = bytes([0xfe]) * 540
        self.client = None
        self.watch = bus.add_signal_receiver(
            self.name_changed, "NameOwnerChanged", "org.freedesktop.DBus",
            bus_name="org.freedesktop.DBus", path="/org/freedesktop/DBus")

    def name_changed(self, name, old_owner, new_owner):
        if name == self.owner and old_owner and not new_owner:
            self.owner = None
            self.lost_owner = True

    @dbus.service.method(SERVICE, in_signature="ss", out_signature="", sender_keyword="sender",
                         async_callbacks=("success", "failure"))
    def StartSession(self, interface, mode, sender, success, failure):
        self.started.append((sender, interface, mode))
        if self.owner:
            failure(dbus.exceptions.DBusException("Session belongs to another client"))
            return
        self.owner = sender
        if self.scenario == "start-cancel":
            # Leave the request pending, as it would be while awaiting authorization.
            self.client.stdin.write(b"\n")
            self.client.stdin.flush()
        else:
            success()

    @dbus.service.method(SERVICE, in_signature="u", out_signature="", sender_keyword="sender",
                         async_callbacks=("success", "failure"))
    def ScanNfc(self, timeout, sender, success, failure):
        self.scanned.append((sender, timeout))
        if sender != self.owner:
            failure(dbus.exceptions.DBusException("No owned GamePad session"))
            return
        if self.scenario == "reject":
            failure(dbus.exceptions.DBusException("Scanner is busy"))
            return
        self.pending = True
        self.polls = 0
        if self.scenario == "cancel-before-reply":
            self.client.stdin.write(b"\n")
            self.client.stdin.flush()
        else:
            success()

    @dbus.service.method(SERVICE, in_signature="", out_signature="", sender_keyword="sender")
    def CancelNfc(self, sender):
        self.cancelled.append(sender)
        self.pending = False

    @dbus.service.method(SERVICE, in_signature="uss", out_signature="", sender_keyword="sender")
    def WriteNfc(self, generation, original, desired, sender):
        if sender != self.owner or generation != self.generation or original != self.pages.hex():
            raise dbus.exceptions.DBusException("Stale write")
        self.writes += 1
        self.write_polls = 0
        self.desired = bytes.fromhex(desired)
        assert len(self.desired) == 540 and self.desired != self.pages
        self.generation += 2 if self.scenario == "write-replaced" else 1

    @dbus.service.method(SERVICE, in_signature="", out_signature="a{sv}", sender_keyword="sender")
    def GetStatus(self, sender):
        owned = sender == self.owner
        state = "found"
        if self.pending:
            self.polls += 1
            if self.scenario in ("cancel", "release"):
                state = "scanning"
                if self.polls == 1:
                    self.client.stdin.write(b"\n")
                    self.client.stdin.flush()
            elif self.polls > 1:  # The first poll deliberately returns the previous tag.
                step = 2 if self.scenario == "replaced" else 1
                self.generation = (self.generation + step) & 0xffffffff
                length = 539 if self.scenario == "short" else 540
                self.pages = bytes((len(self.scanned) + i) % 256 for i in range(length))
                owned = owned and self.scenario != "lost"
                self.pending = False
        if self.writes:
            self.write_polls += 1
            state = "writing" if self.write_polls == 1 else "written"
            if state == "written" and self.scenario != "write-mismatch":
                self.pages = self.desired
        return {"running": dbus.Boolean(bool(self.owner)), "connected": dbus.Boolean(bool(self.owner)),
                "ownedByCaller": dbus.Boolean(owned), "nfcSupported": dbus.Boolean(True),
                "nfcWriteSupported": dbus.Boolean(self.scenario != "write-unsupported"),
                "nfcGeneration": dbus.UInt32(self.generation), "nfcState": state,
                "nfcPages": self.pages.hex() if owned else ""}

    def verify(self):
        if self.scenario == "foreign":
            assert not self.started and not self.scanned and not self.cancelled
            return
        assert len(self.started) == 1
        owner, interface, mode = self.started[0]
        assert interface == "wlan-test" and mode == "real"
        count = {"repeat": 2, "start-cancel": 0}.get(self.scenario, 1)
        assert self.scanned == [(owner, 15000)] * count, self.scanned
        assert self.writes == {"write": 2, "write-mismatch": 1, "write-replaced": 1}.get(self.scenario, 0)
        if self.scenario in ("cancel", "cancel-before-reply"):
            assert self.cancelled == [owner]
        else:
            assert not self.cancelled, self.cancelled
        assert self.lost_owner


def run_tests(binary):
    DBusGMainLoop(set_as_default=True)
    bus = dbus.SessionBus()
    name = dbus.service.BusName(SERVICE, bus, do_not_queue=True)
    # Only the child sees this bus as its system bus.
    env = {**os.environ, "DBUS_SYSTEM_BUS_ADDRESS": os.environ["DBUS_SESSION_BUS_ADDRESS"]}
    for scenario in ("foreign", "start-cancel", "repeat", "short", "replaced", "lost",
                     "reject", "cancel", "cancel-before-reply", "release",
                     "write", "write-unsupported", "write-mismatch", "write-replaced"):
        mock = Barista(bus, name, scenario)
        with subprocess.Popen([binary, scenario], env=env, stdin=subprocess.PIPE) as client:
            mock.client = client
            try:
                deadline = time.monotonic() + 10
                while client.poll() is None or (mock.started and not mock.lost_owner):
                    while GLib.MainContext.default().iteration(False):
                        pass
                    if time.monotonic() >= deadline:
                        raise TimeoutError(scenario)
                    time.sleep(0.005)
                assert client.returncode == 0, scenario
                mock.verify()
                print(f"Passed {scenario}", flush=True)
            finally:
                if client.poll() is None:
                    client.kill()
                mock.watch.remove()
                mock.remove_from_connection()


if __name__ == "__main__":
    if len(sys.argv) == 2:
        sys.exit(subprocess.call(["dbus-run-session", "--", sys.executable, __file__,
                                  "--private-peer", str(Path(sys.argv[1]).resolve())]))
    if len(sys.argv) == 3 and sys.argv[1] == "--private-peer":
        run_tests(sys.argv[2])
    else:
        sys.exit("usage: test_barista_linux_nfc.py PATH_TO_CemuBaristaLinuxNfcTests")
