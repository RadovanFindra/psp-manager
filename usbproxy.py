"""USB proxy for PSP Downloader: lets the PSP use this PC's internet connection.

Start it, connect the PSP with a USB cable and pick "USB cable" in the app.
Every connection the PSP opens (to the server in its config.txt) is made by
this PC and the data is passed through the cable.

    pip install pyusb libusb-package
    python usbproxy.py

Linux: allow your user to open the device (once), then replug the PSP:
    echo 'SUBSYSTEM=="usb", ATTR{idVendor}=="054c", ATTR{idProduct}=="5044", TAG+="uaccess"' \\
        | sudo tee /etc/udev/rules.d/70-pspdl.rules && sudo udevadm control --reload
Windows: once, install the WinUSB driver for "PSP Downloader" (USB ID 054C:5044)
with Zadig (https://zadig.akeo.ie), while the app waits for the PC.
macOS: works as is.

Protocol (see psp-client/main.c, "USB tunnel"): frames of
    u32 magic 'PSDL' | u8 type | u8 pad | u16 conn | u32 len | payload | pad bytes
"""
import argparse
import socket
import struct
import sys
import threading
import time

VID, PID = 0x054C, 0x5044
EP_IN, EP_OUT = 0x81, 0x02
MAGIC = 0x4C445350
HDR = struct.Struct("<IBBHI")
VERSION = "usbproxy 1.0"

T_HELLO, T_OPEN, T_DATA, T_CLOSE = 1, 2, 3, 4
T_HELLO_ACK, T_OPEN_OK, T_OPEN_FAIL, T_RDATA, T_EOF = 0x81, 0x82, 0x83, 0x84, 0x85

CHUNK = 32 * 1024          # bytes per DATA frame to the PSP


def log(msg):
    print(time.strftime("%H:%M:%S"), msg, flush=True)


def human(n):
    for unit in ("B", "KB", "MB", "GB"):
        if n < 1024 or unit == "GB":
            return f"{n:.1f} {unit}" if unit != "B" else f"{n} B"
        n /= 1024


class Disconnected(Exception):
    pass


class UsbLink:
    """Bulk pipe to the PSP (pyusb)."""

    def __init__(self, dev):
        import usb.core
        import usb.util
        self.usb = usb
        self.dev = dev
        try:
            if dev.is_kernel_driver_active(0):
                dev.detach_kernel_driver(0)
        except (NotImplementedError, usb.core.USBError):
            pass
        try:
            dev.set_configuration()
        except usb.core.USBError:
            pass  # already configured (Windows/macOS)
        usb.util.claim_interface(dev, 0)

    def read(self, timeout_ms=1000):
        try:
            return bytes(self.dev.read(EP_IN, 64 * 1024, timeout=timeout_ms))
        except self.usb.core.USBTimeoutError:
            return b""
        except self.usb.core.USBError as e:
            raise Disconnected(str(e))

    def write(self, data):
        try:
            # no timeout: the PSP may be busy writing to the Memory Stick
            self.dev.write(EP_OUT, data, timeout=0)
        except self.usb.core.USBError as e:
            raise Disconnected(str(e))

    def close(self):
        try:
            self.usb.util.release_interface(self.dev, 0)
            self.usb.util.dispose_resources(self.dev)
        except Exception:
            pass


class SocketLink:
    """Same pipe over a TCP socket; used by the tests instead of a PSP."""

    def __init__(self, sock):
        self.sock = sock
        sock.settimeout(1.0)

    def read(self, timeout_ms=1000):
        try:
            data = self.sock.recv(64 * 1024)
        except socket.timeout:
            return b""
        except OSError as e:
            raise Disconnected(str(e))
        if not data:
            raise Disconnected("closed")
        return data

    def write(self, data):
        try:
            self.sock.sendall(data)
        except OSError as e:
            raise Disconnected(str(e))

    def close(self):
        self.sock.close()


def frame(ftype, conn, payload=b""):
    pad = 1 if (HDR.size + len(payload)) % 64 == 0 else 0   # never end on a packet boundary
    return HDR.pack(MAGIC, ftype, pad, conn, len(payload)) + payload + b"\0" * pad


class Session:
    """One PSP connected: parse its frames, make its TCP connections."""

    def __init__(self, link, override=None):
        self.link = link
        self.override = override        # (host, port) to use instead of what the PSP asks
        self.write_lock = threading.Lock()
        self.conn_lock = threading.Lock()
        self.conn_id = 0
        self.sock = None

    def send(self, ftype, conn, payload=b""):
        with self.write_lock:
            self.link.write(frame(ftype, conn, payload))

    def close_conn(self):
        with self.conn_lock:
            sock, self.sock, self.conn_id = self.sock, None, 0
        if sock:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            sock.close()

    def open_conn(self, conn, target):
        self.close_conn()
        host, _, port = target.rpartition(":")
        if self.override:
            host, port = self.override
        try:
            sock = socket.create_connection((host, int(port)), timeout=15)
            sock.settimeout(None)
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except (OSError, ValueError) as e:
            log(f"#{conn} connect {host}:{port} failed: {e}")
            self.send(T_OPEN_FAIL, conn, str(e).encode()[:100])
            return
        with self.conn_lock:
            self.sock, self.conn_id = sock, conn
        self.send(T_OPEN_OK, conn)
        threading.Thread(target=self.pump, args=(conn, sock, f"{host}:{port}"), daemon=True).start()

    def pump(self, conn, sock, target):
        """Server -> PSP for one connection."""
        sent, start = 0, time.time()
        try:
            while True:
                data = sock.recv(CHUNK)
                if not data:
                    break
                if self.conn_id != conn:
                    return                       # the PSP closed it
                self.send(T_RDATA, conn, data)
                sent += len(data)
            if self.conn_id == conn:
                self.send(T_EOF, conn)
        except OSError:
            if self.conn_id == conn:
                self.send(T_EOF, conn)
        except Disconnected:
            return
        secs = time.time() - start
        if sent > 1024 * 1024:
            log(f"#{conn} {target}: {human(sent)} in {secs:.1f} s ({human(sent / max(secs, 0.001))}/s)")

    def run(self):
        buf = b""
        while True:
            data = self.link.read()
            if not data:
                continue
            buf += data
            while len(buf) >= HDR.size:
                magic, ftype, pad, conn, length = HDR.unpack_from(buf)
                if magic != MAGIC:
                    log("bad frame from the PSP, resyncing")
                    buf = b""
                    break
                end = HDR.size + length + pad
                if len(buf) < end:
                    break
                payload, buf = buf[HDR.size:HDR.size + length], buf[end:]
                self.handle(ftype, conn, payload)

    def handle(self, ftype, conn, payload):
        if ftype == T_HELLO:
            self.close_conn()
            log(f"PSP says hello: {payload.decode(errors='replace')}")
            self.send(T_HELLO_ACK, 0, VERSION.encode())
        elif ftype == T_OPEN:
            target = payload.decode(errors="replace")
            # connect in a thread: keep reading the PSP meanwhile
            threading.Thread(target=self.open_conn, args=(conn, target), daemon=True).start()
        elif ftype == T_DATA:
            with self.conn_lock:
                sock = self.sock if self.conn_id == conn else None
            if sock:
                try:
                    sock.sendall(payload)
                except OSError:
                    self.send(T_EOF, conn)
        elif ftype == T_CLOSE:
            if self.conn_id == conn:
                self.close_conn()


def usb_backend():
    try:
        import libusb_package
        return libusb_package.get_libusb1_backend()
    except ImportError:
        return None


def serve_usb(override):
    try:
        import usb.core
    except ImportError:
        sys.exit("pyusb is missing: pip install pyusb libusb-package")
    backend = usb_backend()
    waiting = False
    while True:
        try:
            dev = usb.core.find(idVendor=VID, idProduct=PID, backend=backend)
        except usb.core.NoBackendError:
            sys.exit("libusb not found: pip install libusb-package")
        if dev is None:
            if not waiting:
                log("Waiting for the PSP (start PSP Downloader, choose USB, plug in the cable)...")
                waiting = True
            time.sleep(1)
            continue
        waiting = False
        try:
            link = UsbLink(dev)
        except usb.core.USBError as e:
            log(f"cannot open the PSP: {e}")
            if "Access denied" in str(e) or "Errno 13" in str(e):
                log("no permission: see the udev rule (Linux) / Zadig (Windows) in the header of this file")
            time.sleep(3)
            continue
        log("PSP connected")
        session = Session(link, override)
        try:
            session.run()
        except Disconnected as e:
            log(f"PSP disconnected ({e})")
        finally:
            session.close_conn()
            link.close()
        time.sleep(1)


def serve_test_socket(port, override):
    """Accept one fake PSP on a TCP port (for tests)."""
    srv = socket.create_server(("127.0.0.1", port))
    log(f"test mode: fake PSP link on 127.0.0.1:{port}")
    while True:
        sock, _ = srv.accept()
        session = Session(SocketLink(sock), override)
        try:
            session.run()
        except Disconnected as e:
            log(f"test link closed ({e})")
        finally:
            session.close_conn()


def main():
    parser = argparse.ArgumentParser(description="Share this PC's internet with PSP Downloader over USB")
    parser.add_argument("--server", metavar="HOST:PORT",
                        help="connect here instead of the server in the PSP's config.txt "
                             "(e.g. the server's LAN address)")
    parser.add_argument("--test-port", type=int, help=argparse.SUPPRESS)
    args = parser.parse_args()
    override = None
    if args.server:
        host, _, port = args.server.rpartition(":")
        override = (host, int(port))
    try:
        if args.test_port:
            serve_test_socket(args.test_port, override)
        else:
            serve_usb(override)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
