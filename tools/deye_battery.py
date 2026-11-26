#!/usr/bin/env python3
"""Read Deye inverter battery state through a Solarman V5 Wi-Fi logger (TCP 8899).

No dependencies - standard library only.

Examples:
    python3 tools/deye_battery.py --ip 172.16.103.50 --serial 2712345678
    python3 tools/deye_battery.py --ip 172.16.103.50 --serial 2712345678 --model three-phase
    python3 tools/deye_battery.py --ip 172.16.103.50 --serial 2712345678 --interval 30 --debug
"""

import argparse
import random
import socket
import struct
import sys
import time

# --------------------------------------------------------------------------- registers
# Battery register block per inverter family: (first register, count, field map).
# Field map: name -> (offset in block, signed, scale, unit, value offset)
MODELS = {
    # SUN-xK-SG01LP1 / SG03LP1 / SG05LP1 ... (single-phase hybrid)
    "single-phase": (182, 10, {
        "temperature": (0, False, 0.1, "°C", -1000),  # raw 1000 = 0 °C
        "voltage":     (1, False, 0.01, "V", 0),
        "soc":         (2, False, 1, "%", 0),
        "power":       (8, True, 1, "W", 0),          # + discharging, - charging
        "current":     (9, True, 0.01, "A", 0),
    }),
    # SUN-xK-SG04LP3 / SG01HP3 ... (three-phase hybrid)
    "three-phase": (586, 6, {
        "temperature": (0, False, 0.1, "°C", -1000),
        "voltage":     (1, False, 0.01, "V", 0),
        "soc":         (2, False, 1, "%", 0),
        "power":       (4, True, 1, "W", 0),
        "current":     (5, True, 0.01, "A", 0),
    }),
}


# --------------------------------------------------------------------------- modbus RTU
def modbus_crc(data: bytes) -> bytes:
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if crc & 1 else crc >> 1
    return struct.pack("<H", crc)


def modbus_read_request(slave: int, start: int, count: int) -> bytes:
    pdu = struct.pack(">BBHH", slave, 0x03, start, count)
    return pdu + modbus_crc(pdu)


def modbus_parse_read_response(frame: bytes, slave: int, count: int) -> list[int]:
    if len(frame) < 5:
        raise ValueError(f"Modbus response too short: {frame.hex(' ')}")
    if frame[0] != slave:
        raise ValueError(f"Unexpected slave id {frame[0]}")
    if frame[1] == 0x83:
        raise ValueError(f"Modbus exception code {frame[2]}")
    if frame[1] != 0x03:
        raise ValueError(f"Unexpected function code 0x{frame[1]:02x}")
    byte_count = frame[2]
    # Some Deye loggers append an extra 00 00 after the CRC - use byte_count, ignore the rest.
    body = frame[: 3 + byte_count]
    crc = frame[3 + byte_count: 5 + byte_count]
    if modbus_crc(body) != crc:
        raise ValueError(f"Modbus CRC mismatch: {frame.hex(' ')}")
    if byte_count != count * 2:
        raise ValueError(f"Expected {count * 2} data bytes, got {byte_count}")
    return list(struct.unpack(f">{count}H", frame[3: 3 + byte_count]))


# --------------------------------------------------------------------------- solarman V5
V5_START, V5_END = 0xA5, 0x15
V5_REQUEST, V5_RESPONSE = 0x4510, 0x1510


def v5_checksum(frame: bytes) -> int:
    return sum(frame[1:-2]) & 0xFF


def v5_encode(logger_serial: int, seq: int, modbus_frame: bytes) -> bytes:
    payload = struct.pack("<BHIII", 0x02, 0x0000, 0, 0, 0) + modbus_frame
    frame = bytearray(
        struct.pack("<BHHHI", V5_START, len(payload), V5_REQUEST, seq, logger_serial)
        + payload
        + bytes([0x00, V5_END])
    )
    frame[-2] = v5_checksum(frame)
    return bytes(frame)


def v5_decode(frame: bytes, seq: int, logger_serial: int) -> bytes | None:
    """Return the embedded Modbus frame, or None for a frame that carries no inverter data."""
    if len(frame) < 13 or frame[0] != V5_START or frame[-1] != V5_END:
        raise ValueError(f"Not a V5 frame: {frame.hex(' ')}")
    (length,) = struct.unpack("<H", frame[1:3])
    if len(frame) != 13 + length:
        raise ValueError(f"V5 length mismatch ({len(frame)} vs {13 + length})")
    if frame[-2] != v5_checksum(frame):
        raise ValueError("V5 checksum mismatch")
    (reply_serial,) = struct.unpack("<I", frame[7:11])
    if reply_serial != logger_serial:
        # The logger refuses to forward requests with a wrong serial and replies with its own.
        raise ValueError(f"Wrong logger serial: sent {logger_serial}, logger says it is "
                         f"{reply_serial} - run again with --serial {reply_serial}")
    (control,) = struct.unpack("<H", frame[3:5])
    if control != V5_RESPONSE or frame[11] != 0x02:
        return None  # heartbeat / logger frame, not our answer
    if frame[5] != (seq & 0xFF):
        return None  # answer to some other request
    return frame[25:-2]


def recv_v5_frame(sock: socket.socket) -> bytes:
    def recv_exact(n: int) -> bytes:
        buf = b""
        while len(buf) < n:
            chunk = sock.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("Logger closed the connection")
            buf += chunk
        return buf

    # Resync on the start byte, then read the length and the rest.
    while recv_exact(1)[0] != V5_START:
        pass
    header = recv_exact(2)
    (length,) = struct.unpack("<H", header)
    return bytes([V5_START]) + header + recv_exact(length + 10)


class SolarmanV5:
    def __init__(self, ip: str, serial: int, port: int = 8899, slave: int = 1,
                 timeout: float = 10.0, debug: bool = False):
        self.ip, self.port, self.serial, self.slave = ip, port, serial, slave
        self.timeout, self.debug = timeout, debug
        self.seq = random.randint(0x01, 0xFF)
        self.sock: socket.socket | None = None

    def connect(self):
        self.close()
        self.sock = socket.create_connection((self.ip, self.port), timeout=self.timeout)

    def close(self):
        if self.sock:
            self.sock.close()
            self.sock = None

    def read_holding(self, start: int, count: int) -> list[int]:
        if not self.sock:
            self.connect()
        self.seq = (self.seq + 1) & 0xFF or 1
        request = v5_encode(self.serial, self.seq, modbus_read_request(self.slave, start, count))
        if self.debug:
            print(f">> {request.hex(' ')}", file=sys.stderr)
        self.sock.sendall(request)

        deadline = time.monotonic() + self.timeout
        while time.monotonic() < deadline:
            response = recv_v5_frame(self.sock)
            if self.debug:
                print(f"<< {response.hex(' ')}", file=sys.stderr)
            modbus = v5_decode(response, self.seq, self.serial)
            if modbus is not None:
                return modbus_parse_read_response(modbus, self.slave, count)
        raise TimeoutError("No matching response from logger")


# --------------------------------------------------------------------------- main
def read_battery(client: SolarmanV5, model: str) -> dict:
    start, count, fields = MODELS[model]
    regs = client.read_holding(start, count)
    result = {}
    for name, (offset, signed, scale, unit, value_offset) in fields.items():
        raw = regs[offset]
        if signed and raw >= 0x8000:
            raw -= 0x10000
        result[name] = (round((raw + value_offset) * scale, 2), unit)
    return result


def format_battery(data: dict) -> str:
    power = data["power"][0]
    state = "discharging" if power > 0 else "charging" if power < 0 else "idle"
    return (f"SOC {data['soc'][0]:.0f}% | {data['voltage'][0]:.2f} V | "
            f"{data['current'][0]:+.2f} A | {power:+.0f} W ({state}) | "
            f"{data['temperature'][0]:.1f} °C")


def main():
    p = argparse.ArgumentParser(description="Read Deye battery state via Solarman V5 logger")
    p.add_argument("--ip", required=True, help="Logger (Wi-Fi stick) IP address")
    p.add_argument("--serial", required=True, type=int, help="Logger serial number (from sticker)")
    p.add_argument("--port", type=int, default=8899)
    p.add_argument("--slave", type=int, default=1, help="Modbus slave id (default 1)")
    p.add_argument("--model", choices=MODELS, default="single-phase")
    p.add_argument("--interval", type=float, help="Poll every N seconds (default: read once)")
    p.add_argument("--debug", action="store_true", help="Print raw frames")
    args = p.parse_args()

    client = SolarmanV5(args.ip, args.serial, args.port, args.slave, debug=args.debug)
    try:
        while True:
            try:
                data = read_battery(client, args.model)
                print(f"{time.strftime('%H:%M:%S')}  {format_battery(data)}", flush=True)
            except (OSError, ValueError, TimeoutError, ConnectionError) as e:
                print(f"{time.strftime('%H:%M:%S')}  error: {e}", file=sys.stderr, flush=True)
                client.close()  # reconnect on next poll
                if args.interval is None:
                    sys.exit(1)
            if args.interval is None:
                break
            time.sleep(args.interval)
    except KeyboardInterrupt:
        pass
    finally:
        client.close()


if __name__ == "__main__":
    main()
