#!/usr/bin/env python3
"""Serial provisioning: gives a SysMaker board its identity over its USB serial
port, with the protocol in docs/serial-provisioning.md. The board makes its own
key and sends a certificate request; its private key never leaves it.

    tools/serial_provision.py PORT hello
        What the board says about itself: MAC, chip, firmware, OS, whether it
        is provisioned.
    tools/serial_provision.py PORT csr DEVICE_ID [--out board.csr]
        Has the board make a key and a certificate request (CN = DEVICE_ID).
        The platform signs it (POST /devices/{id}/certificates). The key stays
        in the board's RAM until "provision", or until it restarts.
    tools/serial_provision.py PORT provision DEVICE_ID --hardware "rev 1" --certificate board.crt
                              [--channel stable] [--wifi SSID]
        Hands the board its certificate; it writes its factory data and
        restarts. --wifi adds a factory network (its password from
        FACTORY_WIFI_PASSWORD, or asked).
    tools/serial_provision.py PORT test DEVICE_ID --hardware "rev 1" --ca-cert ca.crt --ca-key ca.key
        csr, then signs it with a CA of your own (openssl), then provision:
        for a test CA and a test broker (or the simulator), never for the
        SysMaker broker, which only trusts the SysMaker Device CA.

PORT is a serial port (/dev/ttyACM0, COM5) or the simulator's pseudo-terminal
(sysmaker-sim --serial). pyserial (ESP-IDF's Python has it) opens it without
touching DTR and RTS, so the board isn't reset; on Linux and macOS the tool
works without it too.
"""
import argparse
import getpass
import json
import os
import subprocess
import sys
import tempfile
import time

PREFIX = "SYSMAKER "


class Line:
    """One serial port, a line at a time."""

    def __init__(self, port: str):
        self.buffer = b""
        try:
            import serial  # pyserial

            self.port = serial.Serial()
            self.port.port = port
            self.port.baudrate = 115200
            self.port.timeout = 0.1
            self.port.dtr = False  # an ESP32's auto-reset would restart it
            self.port.rts = False
            self.port.open()
            self.read = lambda: self.port.read(4096)
            self.write = self.port.write
        except ImportError:
            import termios
            import tty

            self.fd = os.open(port, os.O_RDWR | os.O_NOCTTY)
            tty.setraw(self.fd)
            attributes = termios.tcgetattr(self.fd)
            attributes[4] = attributes[5] = termios.B115200
            termios.tcsetattr(self.fd, termios.TCSANOW, attributes)
            import select

            def read():
                ready, _, _ = select.select([self.fd], [], [], 0.1)
                return os.read(self.fd, 4096) if ready else b""

            self.read = read
            self.write = lambda data: os.write(self.fd, data)

    def ask(self, request: dict, timeout: float = 20.0) -> dict:
        """Sends a request; returns the board's answer to it (log lines skipped)."""
        self.write((PREFIX + json.dumps(request, separators=(",", ":")) + "\n").encode("utf-8"))
        until = time.monotonic() + timeout
        while time.monotonic() < until:
            while b"\n" in self.buffer:
                raw, self.buffer = self.buffer.split(b"\n", 1)
                text = raw.decode("utf-8", "replace").strip("\r")
                if not text.startswith(PREFIX):
                    continue  # the board's log
                try:
                    answer = json.loads(text[len(PREFIX):])
                except ValueError:
                    continue
                # The board says hello by itself when it starts; skip that one
                # unless hello is what was asked.
                if answer.get("op") == request["op"] or "error" in answer:
                    return answer
            self.buffer += self.read()
        sys.exit(f"No answer from the board in {timeout:.0f} s. Is it running SysMaker OS 2 without its identity?")


def checked(answer: dict) -> dict:
    if "error" in answer:
        sys.exit(f"The board says: {answer['error']} ({answer.get('code', '')})")
    return answer


def sign_with_ca(csr: str, ca_cert: str, ca_key: str) -> str:
    with tempfile.TemporaryDirectory() as folder:
        request = os.path.join(folder, "board.csr")
        with open(request, "w", encoding="utf-8") as file:
            file.write(csr)
        result = subprocess.run(
            ["openssl", "x509", "-req", "-in", request, "-CA", ca_cert, "-CAkey", ca_key, "-CAcreateserial",
             "-CAserial", os.path.join(folder, "ca.srl"), "-days", "825", "-sha256"],
            capture_output=True, text=True)
        if result.returncode != 0:
            sys.exit("openssl couldn't sign the request:\n" + result.stderr)
        return result.stdout


def provision_request(args, certificate: str) -> dict:
    request = {"op": "provision", "device_id": args.device_id, "hardware": args.hardware,
               "channel": args.channel, "certificate": certificate}
    if args.wifi:
        password = os.environ.get("FACTORY_WIFI_PASSWORD")
        if password is None:
            password = getpass.getpass(f'Password of "{args.wifi}" (empty for an open network): ')
        request["wifi"] = {"ssid": args.wifi, "password": password}
    return request


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("port")
    steps = parser.add_subparsers(dest="step", required=True)
    steps.add_parser("hello")
    csr = steps.add_parser("csr")
    csr.add_argument("device_id")
    csr.add_argument("--out", help="where the request goes (default: printed)")
    for name in ("provision", "test"):
        step = steps.add_parser(name)
        step.add_argument("device_id")
        step.add_argument("--hardware", required=True, help='the hardware revision, e.g. "rev 1"')
        step.add_argument("--channel", default="stable")
        step.add_argument("--wifi", help="a factory Wi-Fi network (SSID)")
        if name == "provision":
            step.add_argument("--certificate", required=True, help="the board's certificate (PEM)")
        else:
            step.add_argument("--ca-cert", required=True)
            step.add_argument("--ca-key", required=True)
    args = parser.parse_args()

    line = Line(args.port)
    if args.step == "hello":
        print(json.dumps(checked(line.ask({"op": "hello"}, timeout=5)), indent=2))
        return
    if args.step == "csr":
        answer = checked(line.ask({"op": "csr", "device_id": args.device_id}))
        if args.out:
            with open(args.out, "w", encoding="utf-8") as file:
                file.write(answer["csr"])
            print(f"The board's certificate request for {args.device_id} is in {args.out}.")
        else:
            print(answer["csr"], end="")
        return
    if args.step == "provision":
        with open(args.certificate, encoding="utf-8") as file:
            certificate = file.read()
    else:
        answer = checked(line.ask({"op": "csr", "device_id": args.device_id}))
        certificate = sign_with_ca(answer["csr"], args.ca_cert, args.ca_key)
    answer = checked(line.ask(provision_request(args, certificate)))
    print(f"{answer['device_id']} is provisioned; the board restarts with it.")


if __name__ == "__main__":
    main()
