#!/usr/bin/env python3
"""在 r2 的 GE-1 模拟同一机箱的两个端口，验证 r1 收到的 NVIDIA LLDP 不可达前缀。"""

from __future__ import annotations

import ipaddress
import re
import struct

from module_api import cmd, require_devices, run_cmds, should_skip_cleanup, step, wait_check
from top_runner import TopologyRuntime, if_linux_name, run_cmd


SHOW = "show lldp unreachable"
START, MORE, PERIODIC = 0x80, 0x40, 0x01
OUI = bytes.fromhex("48b02d")
WIDE, SHARED, NARROW = "10.0.0.0/8", "10.8.0.0/16", "10.8.0.0/24"
V6, V6_NARROW = "2001:db8::/32", "2001:db8::/48"
FIRST, LAST = "192.0.2.0/24", "198.51.100.0/24"

# CI 镜像自带 perl-base，可用 AF_PACKET 在对端容器内发送原始帧，无需安装 Scapy。
SEND_FRAME = """
my ($iface, $hex) = @ARGV;
open(my $file, "<", "/sys/class/net/$iface/ifindex") or die $!;
my $index = <$file>;
my $frame = pack("H*", $hex);
my ($AF_PACKET, $SOCK_RAW) = (17, 3);
my $type = unpack("n", substr($frame, 12, 2));
my $addr = pack("SnIx3Ca8", $AF_PACKET, $type, $index, 6, substr($frame, 0, 6));
socket(my $sock, $AF_PACKET, $SOCK_RAW, 0) or die $!;
send($sock, $frame, 0, $addr) == length($frame) or die $!;
"""


def _tlv(kind: int, value: bytes) -> bytes:
    return struct.pack("!H", (kind << 9) | len(value)) + value


def _send(
    rt: TopologyRuntime,
    port: str,
    flags: int | None,
    *prefixes: str,
    ttl: int = 120,
    withdraw: bool = False,
    qinq: bool = False,
) -> None:
    frame = bytes.fromhex("0180c200000e 020000000002")
    if qinq:
        frame += bytes.fromhex("88a8 0064 8100 00c8")
    frame += bytes.fromhex("88cc")
    frame += _tlv(1, bytes.fromhex("04 0200000000aa"))
    frame += _tlv(2, b"\x05" + port.encode("ascii"))
    frame += _tlv(3, struct.pack("!H", ttl))
    if flags is not None:
        frame += _tlv(127, OUI + bytes([0, flags]))
        for cidr in prefixes:
            net = ipaddress.ip_network(cidr)
            header = bytes([1 if net.version == 4 else 2, net.prefixlen, 0, 0x80 if withdraw else 0])
            frame += _tlv(127, OUI + header + net.network_address.packed)
    frame = (frame + _tlv(0, b"")).ljust(60, b"\0")
    run_cmd(["docker", "exec", rt.container_name("r2"), "perl", "-e", SEND_FRAME, if_linux_name("GE-1"), frame.hex()])


def _check(rt: TopologyRuntime, command: str, *tokens: str, absent: tuple[str, ...] = ()) -> None:
    wait_check(rt, device="r1", command=command, contains=tokens, not_contains=absent, timeout=12, interval=1)


def _number(rt: TopologyRuntime, command: str, pattern: str) -> int:
    output = cmd(rt, "r1", command)
    match = re.search(pattern, output, re.MULTILINE)
    if not match:
        raise AssertionError(f"Missing {pattern!r} in {command}:\n{output}")
    return int(match.group(1))


def _check_groups(rt: TopologyRuntime, command: str, expected: dict[tuple[int, str], list[str]]) -> None:
    output = cmd(rt, "r1", command)
    actual = {}
    for section in re.split(r"(?m)^Neighbor ID: ", output)[1:]:
        identity = re.match(r"(\d+)\s+Interface: GE-1\s+Chassis ID: 02:00:00:00:00:aa\s+Port ID: (\S+)", section)
        if not identity:
            raise AssertionError(f"Missing source details in {command}:\n{output}")
        key = (int(identity.group(1)), identity.group(2))
        actual[key] = sorted(re.findall(r"(?m)^([0-9a-f.:]+/\d+)$", section))
    if actual != {key: sorted(rows) for key, rows in expected.items()}:
        raise AssertionError(f"Expected {expected} in {command}:\n{output}")


def run(rt: TopologyRuntime, top: dict[str, object]) -> None:
    require_devices(top, ("r1", "r2"))
    try:
        step("Learn shared and overlapping prefixes from two LLDP ports")
        run_cmds(rt, "r1", ["config", "lldp", "if GE-1", "lldp enable", "lldp admin-status rxonly", "end"])
        _check(rt, "show lldp interface", "up rxonly yes")
        _send(rt, "p1", START, WIDE, SHARED, NARROW, V6)
        _send(rt, "p2", START, SHARED, V6_NARROW)
        _check(rt, "show lldp neighbors", "p1", "p2")
        first = _number(rt, "show lldp neighbors", r"^GE-1\s+\S+\s+\S+\s+p1\s+\d+\s+(\d+)\s+4\s*$")
        second = _number(rt, "show lldp neighbors", r"^GE-1\s+\S+\s+\S+\s+p2\s+\d+\s+(\d+)\s+2\s*$")
        peer = f"{SHOW} neighbor {first}"
        p1, p2 = (first, "p1"), (second, "p2")
        _check(rt, SHOW, "Unreachable prefixes: 6", "Matched: 6")
        _check_groups(rt, SHOW, {p1: [WIDE, SHARED, NARROW, V6], p2: [SHARED, V6_NARROW]})

        step("Query all covering networks by IP and exact networks by address and length")
        _check_groups(rt, f"{SHOW} 10.8.0.99", {p1: [WIDE, SHARED, NARROW], p2: [SHARED]})
        _check(rt, f"{peer} ipv4 10.8.1.2", "Matched: 2", WIDE, SHARED, absent=(NARROW, V6))
        _check(rt, f"{SHOW} 10.8.1.2 16", "Matched: 2", SHARED, absent=(WIDE, NARROW, V6))
        _check_groups(rt, f"{SHOW} 10.8.0.0 16", {p1: [SHARED], p2: [SHARED]})
        _check(rt, f"{peer} 10.8.0.0 24", "Matched: 1", absent=(WIDE, SHARED, V6))
        _check_groups(rt, f"{SHOW} 2001:db8::1", {p1: [V6], p2: [V6_NARROW]})
        _check(rt, f"{SHOW} ipv6 2001:db8:: 48", "Matched: 1", V6_NARROW, absent=(V6,))
        _check(rt, f"{SHOW} 2001:db8:: 32", "Matched: 1", absent=(V6_NARROW,))
        _check(rt, f"{SHOW} 10.8.0.0 32", "Matched: 0", absent=("Neighbor ID:",))
        for invalid in ("match 10.8.0.99", "page 2", SHARED, V6, "10.8.0.0 33", "2001:db8:: 129"):
            output = cmd(rt, "r1", f"{SHOW} {invalid}", strict=False)
            if "Error:" not in output:
                raise AssertionError(f"Expected invalid query {invalid!r}:\n{output}")
        _check(rt, f"{peer} ipv6 export", V6, absent=(WIDE, SHARED, "Matched:"))
        exported = cmd(rt, "r1", f"{SHOW} 10.8.0.0 16 export")
        if exported.splitlines().count(SHARED) != 2 or "Neighbor ID:" in exported or "Matched:" in exported:
            raise AssertionError(f"Expected one exported CIDR per source:\n{exported}")

        step("Withdraw only one reference and compare local and aggregate history")
        _send(rt, "p1", START, SHARED, withdraw=True, qinq=True)
        _check(rt, peer, "Unreachable prefixes: 3", WIDE, NARROW, V6, absent=(SHARED,))
        _check(rt, SHOW, "Unreachable prefixes: 5", SHARED)
        seq = _number(rt, f"{peer} history", rf"^\s*(\d+)\s+{first}\s+applied\b")
        _check(
            rt, f"{peer} history {seq}", "Removed: 1", f"{SHARED} W=1", "S=1 M=0",
            "Raw HEX: 0180c200000e02000000000288a80064810000c888cc",
        )
        _check(rt, f"{SHOW} history {seq}", "Removed: 0", "Source MAC: 02:00:00:00:00:02")

        step("Commit periodic IPv4 fragments together and keep IPv6")
        _send(rt, "p1", START | MORE | PERIODIC, FIRST)
        _check(rt, peer, "Pending frames: 1", WIDE, V6, absent=(FIRST,))
        _send(rt, "p1", PERIODIC, LAST)
        _check(rt, peer, "Pending frames: 0", FIRST, LAST, V6, absent=(WIDE, NARROW))
        _check(rt, f"{peer} last-update", "Type: periodic", "Frames: 2", f"{FIRST} W=0", f"{LAST} W=0")

        step("Discard conflicting W flags without partially applying a withdrawal")
        _send(rt, "p1", START | MORE, FIRST, withdraw=True)
        _send(rt, "p1", 0, FIRST)
        _check(rt, f"{peer} history", "discarded")
        _check(rt, peer, "Pending frames: 0", FIRST, LAST, V6)

        step("Honor shutdown and refresh TTL from ordinary LLDP frames")
        _send(rt, "p2", None, ttl=0)
        _check(rt, SHOW, "Unreachable prefixes: 3", FIRST, LAST, V6, absent=(SHARED,))
        cmd(rt, "r1", "clear lldp neighbors")
        _check(rt, "show lldp neighbors", "No LLDP neighbor")
        _check(rt, peer, "Unreachable prefixes: 3", FIRST, LAST, V6)
        _send(rt, "p1", None, ttl=4)
        wait_check(
            rt, device="r1", command="show lldp neighbors detail", contains=["Unreachable : 3"],
            regex=[r"TTL\s*:\s*[1-4] sec remaining"], timeout=5, interval=1,
        )
        _check(rt, SHOW, "Unreachable prefixes: 0")
        _check(rt, peer, f"Neighbor {first} offline")
        _check(rt, f"{peer} history", "reset")

        step("Show and export all 21 entries, then flush with an empty immediate update")
        hosts = [f"192.0.2.{i}/32" for i in range(101, 122)]
        _send(rt, "p1", START, *hosts)
        _check(rt, SHOW, "Matched: 21", *hosts, absent=("Page:",))
        _check(rt, f"{SHOW} ipv4 export", *hosts, absent=("Matched:", "Neighbor ID:"))
        _send(rt, "p1", START)
        _check(rt, SHOW, "Unreachable prefixes: 0")

        step("Disable reception and clear both active and pending prefixes")
        _send(rt, "p1", START, FIRST)
        _send(rt, "p1", START | MORE, LAST)
        _check(rt, SHOW, FIRST, "Pending frames: 1")
        run_cmds(rt, "r1", ["config", "if GE-1", "no lldp enable", "end"])
        _check(rt, SHOW, "Unreachable prefixes: 0", "Pending frames: 0")
        wait_check(
            rt, device="r1", command="show lldp statistics", contains=["Unreachable : 0"],
            regex=[rf"Prefix {key}\s*:\s*[1-9]\d*" for key in ("applied", "discarded", "resets")],
            timeout=5, interval=1,
        )
    finally:
        if not should_skip_cleanup():
            run_cmds(
                rt, "r1",
                ["end", "config", "if GE-1", "no lldp admin-status", "lldp enable", "exit", "no lldp", "end"],
                strict=False,
            )
