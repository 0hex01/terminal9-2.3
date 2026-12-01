"""Per-pane outbound IP policy. Runs inside a fresh, dedicated network namespace."""
import ipaddress
import json
import secrets
import struct
import subprocess
import time


def destination(data):
    if not data:
        return None
    if data[0] >> 4 == 4 and len(data) >= 20:
        off, proto, ip = (data[0] & 15) * 4, data[9], data[16:20]
        if off < 20 or int.from_bytes(data[6:8], "big") & 0x3fff:
            return None
    elif data[0] >> 4 == 6 and len(data) >= 40:
        off, proto, ip = 40, data[6], data[24:40]
    else:
        return None
    addr = str(ipaddress.ip_address(ip))
    if proto in (6, 17) and len(data) >= off + (20 if proto == 6 else 8):
        return ("TCP" if proto == 6 else "UDP", addr, struct.unpack_from("!H", data, off+2)[0])
    if (len(ip), proto) in ((4, 1), (16, 58)) and len(data) >= off + 8:
        return ("ICMP" if proto == 1 else "ICMPv6", addr, None)
    return None


def nft(rules):
    subprocess.run(["/usr/sbin/nft", "-f", "-"], input=rules.encode(), check=True)


RULES = """table inet terminal9 {
 chain outbound {
  type filter hook output priority filter; policy drop;
  ct direction reply accept
  ip6 hoplimit 255 icmpv6 type { nd-router-solicit, nd-neighbor-solicit, nd-neighbor-advert } accept
  meta l4proto { tcp, udp, icmp, ipv6-icmp } queue num 0
 }
}
"""


class Gate:
    def __init__(self, control):
        self.control = control
        self.allowed = set()
        self.pending = {}
        self.cooldown = {}
        self.enabled = True

    def set_enabled(self, enabled):
        if self.enabled == enabled:
            return
        self.enabled = enabled
        for token, _, _ in list(self.pending.values()):
            self.decide(token, not enabled)
        self.allowed.clear()
        self.cooldown.clear()
        self.control.send(json.dumps({"reset_requests": True}).encode())

    def packet(self, packet):
        if not self.enabled:
            packet.accept()
            return
        dest = destination(packet.get_payload())
        if dest is None or dest in self.cooldown:
            packet.drop()
        elif dest in self.allowed:
            packet.accept()
        elif dest in self.pending:
            held = self.pending[dest][2]
            if len(held) >= 16:
                packet.drop()
            else:
                packet.retain()
                held.append(packet)
        elif len(self.pending) >= 16 or len(self.allowed) >= 4096:
            packet.drop()
        else:
            token = secrets.token_hex(24)
            packet.retain()
            self.pending[dest] = token, time.monotonic()+45, [packet]
            self.control.send(json.dumps([token, *dest]).encode())

    def decide(self, token, allow):
        for dest, (t, _, held) in list(self.pending.items()):
            if t != token:
                continue
            del self.pending[dest]
            if allow:
                self.allowed.add(dest)
            elif len(self.cooldown) < 4096:
                self.cooldown[dest] = time.monotonic()+5
            for packet in held:
                (packet.accept if allow else packet.drop)()
            return True
        return False

    def expire(self):
        now = time.monotonic()
        for token, deadline, _ in list(self.pending.values()):
            if now >= deadline:
                self.decide(token, False)
        self.cooldown = {d: end for d, end in self.cooldown.items() if end > now}
