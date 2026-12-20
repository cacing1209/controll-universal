"""Finds controllers on the LAN by probing the web config port.

    python scan_controller.py                      # auto: scans the /24 of every local IPv4
    python scan_controller.py --ip 192.168.50      # 3 octets: scans 192.168.50.1 .. .254
    python scan_controller.py --ip 192.168.50.17   # one host
    python scan_controller.py --ip 192.168.50.0/24 --port 1080 --json

A host counts as a controller when GET /api/id answers the identity JSON that web_config serves
(no login needed). Anything else listening on the port is reported as "port open, not a controller",
which is what tells a filtered port apart from a wrong one.

One board answers on every address it has: Ethernet and WiFi may sit in the same subnet, so a
single controller shows up twice in a scan. Replies carrying the same eth_ip/wifi_ip pair are
folded into one entry and its addresses are listed per interface.
"""
import argparse
import ipaddress
import json
import socket
import sys
from concurrent.futures import ThreadPoolExecutor

DEFAULT_PORT = 1080  # CONFIG_CONTROLLER_WEB_PORT
ID_PATH = "/api/id"
DEVICE = "controller_master"


def local_ipv4s():
    """IPv4 addresses of this machine: the one toward the default route plus the hostname's."""
    found = []
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 53))  # no packet is sent; just picks the outgoing interface
        found.append(s.getsockname()[0])
    except OSError:
        pass
    finally:
        s.close()
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            found.append(info[4][0])
    except socket.gaierror:
        pass
    out = []
    for ip in found:
        if ip not in out and not ip.startswith("127."):
            out.append(ip)
    return out


def hosts_of(spec):
    """"192.168.50" / "192.168.50.0/24" / "192.168.50.17" -> list of addresses to probe."""
    spec = spec.strip()
    if spec.count(".") == 2 and "/" not in spec:
        spec += ".0/24"
    try:
        if "/" in spec:
            net = ipaddress.ip_network(spec, strict=False)
            if net.version != 4:
                raise ValueError("IPv4 only")
            return [str(h) for h in (net.hosts() if net.prefixlen < 32 else [net.network_address])]
        return [str(ipaddress.IPv4Address(spec))]
    except ValueError as e:
        raise ValueError(f"bad --ip {spec!r}: {e}") from None


def ask_id(ip, port, timeout):
    """One HTTP/1.0 exchange on an open socket: the identity dict, or None for anything else."""
    req = f"GET {ID_PATH} HTTP/1.0\r\nHost: {ip}:{port}\r\nConnection: close\r\n\r\n".encode()
    with socket.create_connection((ip, port), timeout) as s:
        s.settimeout(timeout)
        s.sendall(req)
        chunks, total = [], 0
        while total < 4096:
            chunk = s.recv(4096)
            if not chunk:
                break
            chunks.append(chunk)
            total += len(chunk)
    head, _, body = b"".join(chunks).partition(b"\r\n\r\n")
    if not head.startswith(b"HTTP/1.") or b" 200" not in head.split(b"\r\n", 1)[0]:
        return None
    try:
        info = json.loads(body)
    except ValueError:
        return None
    return info if isinstance(info, dict) and info.get("device") == DEVICE else None


def probe(ip, port, timeout, tries):
    """Returns (ip, identity dict) for a controller, (ip, None) for another listener, else None.

    The controller serves this page from 4 sockets while its uplink task holds a TLS connection,
    so a single tight exchange can lose the race; a listener that answered once is retried before
    it is written off as "not a controller". Hosts that never accept are reported as absent.
    """
    listening = False
    for _ in range(tries):
        try:
            info = ask_id(ip, port, timeout)
        except OSError:
            if not listening:
                continue
            info = None
        listening = True
        if info:
            return ip, info
    return (ip, None) if listening else None


def board_key(ip, info):
    """Addresses of one board must collapse into a single entry; falls back to the address itself."""
    ips = tuple(sorted(a for a in (info.get("eth_ip"), info.get("wifi_ip")) if a))
    return ips or (ip,)


def group(found):
    """[(ip, identity)] -> [(identity, [address that answered])], one entry per board, scan order."""
    boards, order = {}, []
    for ip, info in found:
        key = board_key(ip, info)
        if key not in boards:
            boards[key] = (info, [])
            order.append(key)
        boards[key][1].append(ip)
    return [boards[key] for key in order]


def addresses(info, seen):
    """[(interface, ip, answered)] for the board: its own eth/wifi first, then anything else (setup AP)."""
    out, rest = [], list(seen)
    for label in ("eth", "wifi"):
        ip = info.get(label + "_ip")
        if ip:
            answered = ip in rest
            if answered:
                rest.remove(ip)
            out.append((label, ip, answered))
    return out + [("ap", ip, True) for ip in rest]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ip", action="append", metavar="PREFIX",
                    help="3 octets (192.168.50), a CIDR (192.168.50.0/24) or one host; repeatable. "
                         "Default: the /24 of every local IPv4")
    ap.add_argument("--port", type=int, default=DEFAULT_PORT, help=f"web config port (default {DEFAULT_PORT})")
    ap.add_argument("--timeout", type=float, default=0.6, help="per-attempt timeout in seconds (default 0.6)")
    ap.add_argument("--tries", type=int, default=2, metavar="N",
                    help="attempts per listening host before it is written off (default 2)")
    ap.add_argument("--workers", type=int, default=128, help="parallel probes (default 128)")
    ap.add_argument("--json", action="store_true", help="print the result as JSON instead of a table")
    args = ap.parse_args()
    if not 1 <= args.port <= 65535:
        ap.error("--port must be 1..65535")
    if args.tries < 1:
        ap.error("--tries must be at least 1")

    specs = args.ip
    if not specs:
        specs = [ip.rsplit(".", 1)[0] for ip in local_ipv4s()]
        if not specs:
            ap.error("no local IPv4 found; give the network with --ip 192.168.50")
        if not args.json:
            print(f"auto: local address(es) {', '.join(local_ipv4s())}")
    targets = []
    for spec in specs:
        try:
            for ip in hosts_of(spec):
                if ip not in targets:
                    targets.append(ip)
        except ValueError as e:
            ap.error(str(e))

    if not args.json:
        print(f"scanning {len(targets)} host(s) on port {args.port} ...")
    with ThreadPoolExecutor(max_workers=min(args.workers, max(len(targets), 1))) as pool:
        results = [r for r in pool.map(lambda ip: probe(ip, args.port, args.timeout, args.tries), targets) if r]
    found = [(ip, info) for ip, info in results if info]
    others = [ip for ip, info in results if not info]
    boards = group(found)

    if args.json:
        json.dump({"port": args.port, "scanned": len(targets),
                   "controllers": [dict(ip=seen[0], seen=seen, **info) for info, seen in boards],
                   "other_listeners": others}, sys.stdout, indent=2)
        print()
        return 0 if found else 1

    if boards:
        print(f"  {len(boards)} controller(s) on {sum(len(s) for _, s in boards)} address(es)")
    for info, seen in boards:
        print(f"  controller  fw {info.get('fw', '?')}  "
              f"server {'ok' if info.get('server_ok') else 'down'}  queued {info.get('queued', '?')}")
        for label, ip, answered in addresses(info, seen):
            print(f"      {label:4}  http://{ip}:{args.port}/"
                  + ("" if answered else "  (no answer on this scan)"))
    for ip in others:
        print(f"  port open, not a controller  {ip}:{args.port}")
    if not found:
        print(f"no controller answered {ID_PATH} on port {args.port}.")
        print("Check: board powered and on this LAN, correct port (CONTROLLER_WEB_PORT), "
              "and client isolation / AP isolation off on the router.")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
