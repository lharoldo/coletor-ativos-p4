#!/usr/bin/env python3
"""Sensor de referência para Linux: mesmo formato MQTT do firmware ESP32-P4.

Serve para testar o servidor sem a placa e comparar a cobertura. Precisa de CAP_NET_RAW.
Variáveis: IFACE, ID, MQTT_HOST, MQTT_USER, MQTT_PASS.
"""
import fcntl, ipaddress, json, os, socket, struct, threading, time
import paho.mqtt.client as mqtt

IF, ID = os.environ.get("IFACE", "eth0"), os.environ.get("ID", "linux-01")
P = ["arp", "ipv4", "ipv6", "dhcp", "mdns", "ssdp", "profinet", "lldp", "outro"]
s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(3))
s.bind((IF, 0))
s.setsockopt(263, 1, struct.pack("iHH8s", socket.if_nametoindex(IF), 1, 0, b""))   # promíscuo
k = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
io = lambda c: fcntl.ioctl(k.fileno(), c, struct.pack("256s", IF.encode()))
IP, MASC, EU = io(0x8915)[20:24], io(0x891B)[20:24], io(0x8927)[18:24]
REDE = ipaddress.ip_network(f"{socket.inet_ntoa(IP)}/{socket.inet_ntoa(MASC)}", strict=False)
mx, at, pr, tot, varrer = threading.Lock(), {}, dict.fromkeys(P, 0), [0, 0, 0, 0], threading.Event()
t00 = time.time()
limpa = lambda b: "".join(chr(c) for c in b if 32 <= c < 127 and c not in (34, 92))[:31]


def dhcp(a, p):
    if len(p) < 241 or p[0] != 1:
        return
    i = 240
    while i + 1 < len(p) and p[i] != 255:
        if p[i] == 0:
            i += 1
            continue
        if p[i] == 12:
            a["nome"] = limpa(p[i + 2:i + 2 + p[i + 1]])
        i += 2 + p[i + 1]


def dcp(a, p):
    if len(p) < 12 or p[:2] != b"\xfe\xff":
        return
    i, fim = 12, min(len(p), 12 + int.from_bytes(p[10:12], "big"))
    while i + 4 <= fim:
        n = int.from_bytes(p[i + 2:i + 4], "big")
        if p[i:i + 2] == b"\x02\x02":
            a["pn"] = limpa(p[i + 6:i + 4 + n])
        i += 4 + n + (n & 1)


def escuta():
    while True:
        b, end = s.recvfrom(2048)
        if end[2] == 4 or len(b) < 14 or b[6] & 1:       # saída própria / origem inválida
            continue
        et, p, ip, t = int.from_bytes(b[12:14], "big"), b[14:], None, "outro"
        with mx:
            a = at.setdefault(b[6:12], dict(ip="", quadros=0, bytes=0, nome="", pn="", protos=set()))
            if et == 0x0806:
                t, ip = "arp", p[14:18]
            elif et == 0x0800 and len(p) >= 20:
                t, ip, h = "ipv4", p[12:16], (p[0] & 15) * 4
                if p[9] == 17:
                    sp, dp = struct.unpack("!HH", p[h:h + 4].ljust(4, b"\0"))
                    if (sp, dp) == (68, 67):
                        t = "dhcp"; dhcp(a, p[h + 8:])
                    elif dp == 5353: t = "mdns"
                    elif dp == 1900: t = "ssdp"
            elif et == 0x86DD:
                t = "mdns" if p[6:7] == b"\x11" and p[42:44] == b"\x14\xe9" else "ipv6"
            elif et == 0x8892:
                t = "profinet"; dcp(a, p)
            elif et == 0x88CC:
                t = "lldp"
            if ip and any(ip) and ipaddress.ip_address(ip) in REDE:
                a["ip"] = socket.inet_ntoa(ip)
            a["quadros"] += 1; a["bytes"] += len(b); a["t"] = time.time(); a["protos"].add(t)
            pr[t] += 1; tot[0] += 1; tot[1] += len(b)
            if b[0] & 1: tot[2 if b[0] == 255 else 3] += 1


def sondas():
    n = 0
    while True:
        for h in REDE.hosts():
            if h.packed != IP:
                s.send(b"\xff" * 6 + EU + b"\x08\x06\0\x01\x08\0\x06\x04\0\x01" + EU + IP + b"\0" * 6 + h.packed + b"\0" * 18)
            time.sleep(.01)
        if n % 5 == 0:
            s.send(b"\x01\x0e\xcf\0\0\0" + EU + bytes.fromhex("8892fefe05000000000100800004ffff0000").ljust(48, b"\0"))
        n += 1
        st["varreduras"] = n
        varrer.wait(60); varrer.clear()


st = dict(online=True, tipo="linux", fw="sensor_linux", ip=socket.inet_ntoa(IP), mac=EU.hex(":"), varreduras=0)
c = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="coletor-" + ID)
c.will_set(f"coletor/{ID}/status", '{"online":false}', 1, True)
c.on_connect = lambda c, *a: c.subscribe(f"coletor/{ID}/cmd", 1)
c.on_message = lambda c, u, m: varrer.set() if m.payload == b"varrer" else None
if os.environ.get("MQTT_USER"):
    c.username_pw_set(os.environ["MQTT_USER"], os.environ.get("MQTT_PASS"))
c.connect_async(os.environ["MQTT_HOST"], 1883, 15)
c.loop_start()
for f in (escuta, sondas):
    threading.Thread(target=f, daemon=True).start()
ant, pa, seg = list(tot), dict(pr), 0
while True:
    time.sleep(1); seg += 1
    with mx:
        n, p = list(tot), dict(pr)
    c.publish(f"coletor/{ID}/trafego", json.dumps(dict(qps=n[0] - ant[0], bps=(n[1] - ant[1]) * 8, bcast=n[2] - ant[2],
              mcast=n[3] - ant[3], total=n[0], protos={x: p[x] - pa[x] for x in P})))
    ant, pa = n, p
    if seg % 10 == 1:
        with mx:
            l = [dict(mac=m.hex(":"), ip=a["ip"], quadros=a["quadros"], bytes=a["bytes"], idade=int(time.time() - a["t"]),
                      nome=a["nome"], pn=a["pn"], protos=sorted(a["protos"])) for m, a in at.items()]
        c.publish(f"coletor/{ID}/status", json.dumps({**st, "uptime": int(time.time() - t00), "ativos": len(l)}), 1, True)
        ps = [l[i:i + 25] for i in range(0, len(l), 25)]
        for i, x in enumerate(ps):
            c.publish(f"coletor/{ID}/ativos", json.dumps(dict(parte=i + 1, partes=len(ps), ativos=x)))
