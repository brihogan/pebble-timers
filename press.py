#!/usr/bin/env python
"""Send precise button presses to the emery emulator via the phonesim.

Unlike `sendkey` on the QEMU monitor (which can't hold a button, and is known
to delay/replay presses), this speaks QemuButton over the phonesim websocket,
so long presses work: press.py select:700 up down select

Run with the pebble-tool venv python:
  ~/.local/share/uv/tools/pebble-tool/bin/python press.py <button>[:<hold_ms>] ...
"""
import sys
import time

from libpebble2.communication import PebbleConnection
from libpebble2.communication.transports.websocket import MessageTargetPhone
from libpebble2.communication.transports.websocket.protocol import WebSocketRelayQemu
from pebble_tool.sdk.emulator import ManagedEmulatorTransport

BITS = {'back': 1, 'up': 2, 'select': 4, 'down': 8}


def main():
    transport = ManagedEmulatorTransport('emery')
    pebble = PebbleConnection(transport)
    pebble.connect()
    pebble.run_async()
    for spec in sys.argv[1:]:
        name, _, ms = spec.partition(':')
        hold = int(ms or 80)
        transport.send_packet(WebSocketRelayQemu(protocol=8, data=bytes([BITS[name]])),
                              target=MessageTargetPhone())
        time.sleep(hold / 1000.0)
        transport.send_packet(WebSocketRelayQemu(protocol=8, data=bytes([0])),
                              target=MessageTargetPhone())
        time.sleep(0.3)
    time.sleep(0.3)
    # leaving websocket clients open wedges the phonesim eventually
    try:
        transport.ws.close()
    except Exception:
        pass


if __name__ == '__main__':
    main()
