#!/usr/bin/env python3
"""First look at a real SIMCom module on this computer. Run it before gsm_device.

Finds the module's serial ports, sees which ones answer AT commands, and reports the firmware, SIM, network
and audio commands. It only asks: it never sends a PIN, never dials and changes no settings.
"""
import argparse, os, re, select, sys, termios, time, tty
from pathlib import Path

VENDOR = "1e0e"                                             # SIMCom
SYSFS = Path(os.environ.get("MODULE_CHECK_SYSFS", "/sys/bus/usb/devices"))      # changed by the tests


class Port:
    def __init__(self, path):
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        self.saved = termios.tcgetattr(self.fd)
        tty.setraw(self.fd)
        termios.tcflush(self.fd, termios.TCIOFLUSH)

    def ask(self, cmd, timeout=3.0):
        """Returns the answer's lines, without the echo. The last one is OK or an error; [] means silence."""
        try:
            os.write(self.fd, cmd.encode() + b"\r")
        except OSError:
            return []
        data, end = b"", time.monotonic() + timeout
        while time.monotonic() < end:
            if select.select([self.fd], [], [], 0.1)[0]:
                try:
                    data += os.read(self.fd, 4096)
                except OSError:
                    return []
            lines = [x.strip() for x in data.decode(errors="replace").splitlines() if x.strip() and x.strip() != cmd]
            if lines and (lines[-1] == "OK" or lines[-1].startswith(("ERROR", "+CME ERROR"))):
                return lines
        return []

    def close(self):
        termios.tcsetattr(self.fd, termios.TCSANOW, self.saved)
        os.close(self.fd)


def stable_name(dev):
    """ttyUSB numbers change when other devices are plugged in; these names do not."""
    for link in sorted(Path("/dev/serial/by-id").glob("*")) if Path("/dev/serial/by-id").is_dir() else []:
        if link.resolve() == Path(dev):
            return str(link)
    return dev


def find_ports():
    """[(interface number, device)] of the first SIMCom device."""
    for d in sorted(SYSFS.glob("*")):
        try:
            vendor, product = (d / "idVendor").read_text().strip(), (d / "idProduct").read_text().strip()
        except OSError:
            continue
        if vendor != VENDOR:
            continue
        print(f"USB device {vendor}:{product} at {d.name}")
        ports = []
        for i in sorted(SYSFS.glob(f"{d.name}:*")):
            for t in [*i.glob("ttyUSB*"), *i.glob("tty/ttyACM*")]:
                ports.append((int((i / "bInterfaceNumber").read_text(), 16), f"/dev/{t.name}"))
        if not ports:
            print("  It has no serial ports. Load the driver with: sudo modprobe option")
        return sorted(ports)
    return None


def running(name):
    for p in Path("/proc").glob("[0-9]*/comm"):
        try:
            if p.read_text().strip() == name[:15]:
                return True
        except OSError:
            pass
    return False


def value(lines, default="?"):
    """The text after "+XXX: ", or the first line."""
    if not lines or lines[-1] != "OK" or len(lines) < 2:
        return default if not lines or lines[-1] == "OK" else lines[-1]
    return re.sub(r"^\+\w+: *", "", lines[0])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("ports", nargs="*", help="serial ports to look at, instead of searching for the module")
    a = ap.parse_args()

    if running("ModemManager"):
        print("ModemManager is running and may use the module at the same time. Stop it first:\n  sudo systemctl stop ModemManager\n")
    ports = [(None, p) for p in a.ports] or find_ports()
    if ports is None:
        sys.exit(f"No SIMCom module found (USB vendor {VENDOR}). Is it powered on and connected? Compare with: lsusb")
    if not ports:
        sys.exit(1)

    answering, others = [], []
    print("\nPorts:")
    for interface, dev in ports:
        where = f"interface {interface}, " if interface is not None else ""
        try:
            p = Port(dev)
        except PermissionError:
            sys.exit(f"  {dev}: no permission. On Arch: sudo usermod -aG uucp $USER, then log in again (Debian, Ubuntu: dialout)")
        except (OSError, termios.error) as e:
            print(f"  {dev}: {where}cannot be opened ({e})")
            continue
        ok = any(p.ask("AT", 1.0)[-1:] == ["OK"] for _ in range(2))
        p.close()
        (answering if ok else others).append(dev)
        print(f"  {dev}: {where}{'answers AT commands' if ok else 'does not answer AT commands'}")
    if not answering:
        sys.exit("\nNo port answers AT commands. The module may still be starting; try again in 20 seconds.")

    p = Port(answering[0])
    ask = lambda cmd: p.ask(cmd)
    print(f"\nModel     {value(ask('AT+CGMM'))}\nFirmware  {value(ask('AT+CGMR'))}")
    sim, spic = value(ask("AT+CPIN?")), value(ask("AT+SPIC"), "")
    tries = spic.split(",")[0] if re.match(r"\d+,", spic) else "unknown"
    print(f"SIM       {sim}; PIN tries left: {tries}")
    if sim == "READY":
        stat = lambda cmd: (re.findall(r"^\d+, *(\d+)", value(ask(cmd))) or ["?"])[0]
        names = {"0": "not registered", "1": "registered", "2": "searching", "3": "refused", "4": "unknown", "5": "registered, roaming"}
        cs, lte = stat("AT+CREG?"), stat("AT+CEREG?")
        rssi = value(ask("AT+CSQ")).split(",")[0]
        signal = f"{int(rssi) * 2 - 113} dBm" if rssi.isdigit() and int(rssi) <= 31 else "unknown"
        print(f"Network   {value(ask('AT+COPS?'))}; voice: {names.get(cs, cs)}; LTE: {names.get(lte, lte)}; signal {signal}")
    print("\nAudio over USB:")
    for cmd in ("AT+CPCMREG=?", "AT+CPCMFRM=?"):
        lines = ask(cmd)
        print(f"  {cmd[:-2]:11} {'supported: ' + value(lines, 'yes') if lines[-1:] == ['OK'] else 'NOT supported by this firmware' if lines else 'no answer'}")
    p.close()

    print(f"\nFor module.conf:\n  at = {stable_name(answering[0])}")
    for dev in others:
        print(f"  pcm = {stable_name(dev)}    <- candidate")
    print("SIMCom's note for your firmware should say which port carries the audio." +
          ("" if others else " Every port answers AT commands, so it may share one of them."))


if __name__ == "__main__":
    main()
