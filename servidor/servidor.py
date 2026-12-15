#!/usr/bin/env python3
"""Servidor do coletor de ativos: MQTT -> SQLite -> painel web ao vivo (SSE).

Assina coletor/+/{status,trafego,ativos,novo}. Variáveis: MQTT_HOST, MQTT_PORT, MQTT_USER, MQTT_PASS, PORTA, DADOS.
"""
import json, os, queue, re, sqlite3, threading, time
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import paho.mqtt.client as mqtt

DADOS = os.environ.get("DADOS", "/var/lib/coletor")
WWW = os.path.join(os.path.dirname(os.path.abspath(__file__)), "www")
PRESENTE_S, SAIU_S, APRENDE_S, SLOT = 150, 600, 300, 600
MAC = re.compile(r"^([0-9a-f]{2}:){5}[0-9a-f]{2}$")

mx = threading.RLock()
db = sqlite3.connect(os.path.join(DADOS, "coletor.db"), check_same_thread=False)
db.executescript("""
PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;
CREATE TABLE IF NOT EXISTS ativo(mac TEXT PRIMARY KEY, ip TEXT, ips TEXT, nome TEXT, pn TEXT, protos TEXT, primeiro REAL, ultimo REAL, presente INT);
CREATE TABLE IF NOT EXISTS presenca(slot INT, mac TEXT, PRIMARY KEY(slot, mac)) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS trafego(minuto INT, coletor TEXT, qps REAL, bps REAL, protos TEXT, PRIMARY KEY(minuto, coletor)) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS evento(id INTEGER PRIMARY KEY, ts REAL, tipo TEXT, mac TEXT, txt TEXT);
""")
ativos = {}
for r in db.execute("SELECT mac,ip,ips,nome,pn,protos,primeiro,ultimo,presente FROM ativo"):
    ativos[r[0]] = dict(mac=r[0], ip=r[1], ips=json.loads(r[2]), nome=r[3], pn=r[4], protos=json.loads(r[5]),
                        primeiro=r[6], ultimo=r[7], presente=r[8], taxa=0.0, por={})
inicio = time.time()
aprende_ate = inicio + APRENDE_S if not ativos else 0
coletores, vivo, minuto = {}, {}, {}
clientes = set()
apelidos, fabricantes = {}, {}


def carrega_nomes():
    """nomes.tsv (mac<TAB>nome) é atualizado de fora; relido quando muda."""
    p, ant = os.path.join(DADOS, "nomes.tsv"), 0
    while True:
        try:
            m = os.stat(p).st_mtime
            if m != ant:
                novo = {}
                for l in open(p, encoding="utf-8"):
                    c = l.rstrip("\n").split("\t")
                    if len(c) >= 2 and c[1]:
                        novo[c[0].lower()] = c[1]
                with mx:
                    apelidos.clear(); apelidos.update(novo)
                ant = m
        except OSError:
            pass
        time.sleep(30)


def fabricante(mac):
    if int(mac[:2], 16) & 2:
        return "MAC local/aleatório"
    return fabricantes.get(mac[:8].replace(":", "").upper(), "desconhecido")


def rotulo(a):
    return apelidos.get(a["mac"]) or a["nome"] or a["pn"] or ""


def difunde(tipo, d):
    s = f"event: {tipo}\ndata: {json.dumps(d, ensure_ascii=False)}\n\n".encode()
    for q in list(clientes):
        try:
            q.put_nowait(s)
        except queue.Full:
            clientes.discard(q)


def evento(tipo, mac, txt):
    ts = time.time()
    db.execute("INSERT INTO evento(ts,tipo,mac,txt) VALUES(?,?,?,?)", (ts, tipo, mac, txt))
    difunde("evento", dict(ts=ts, tipo=tipo, mac=mac, txt=txt))


def ve(col, x):
    mac = str(x.get("mac", "")).lower()
    if not MAC.match(mac):
        return
    ag = time.time()
    visto, quadros, ip = ag - max(0, float(x.get("idade", 0))), int(x.get("quadros", 0)), str(x.get("ip", ""))
    a = ativos.get(mac)
    if a is None:
        a = ativos[mac] = dict(mac=mac, ip=ip, ips=[ip] if ip else [], nome="", pn="", protos=[],
                               primeiro=visto, ultimo=visto, presente=1, taxa=0.0, por={})
        if ag > aprende_ate:
            a["nome"] = str(x.get("nome", ""))[:40]
            evento("novo", mac, f"Aparelho novo: {rotulo(a) or fabricante(mac)} {ip}".strip())
    if ip and ip not in a["ips"]:
        if a["ips"] and ag > aprende_ate:
            evento("ip", mac, f"{rotulo(a) or mac}: IP novo {ip} (antes {a['ip']})")
        a["ips"] = (a["ips"] + [ip])[-12:]
    if ip:
        a["ip"] = ip
    a["nome"] = str(x.get("nome", ""))[:40] or a["nome"]
    a["pn"] = str(x.get("pn", ""))[:40] or a["pn"]
    a["protos"] = sorted(set(a["protos"]) | {str(p)[:12] for p in x.get("protos", [])[:12]})
    q0, t0 = a["por"].get(col, (quadros, ag))
    if ag - t0 > 1:
        a["taxa"] = max(0, quadros - q0) / (ag - t0)      # contador zera se o coletor reinicia
    a["por"][col] = (quadros, ag)
    a["ultimo"] = max(a["ultimo"], visto)


def publico(a, ag):
    return dict(mac=a["mac"], ip=a["ip"], ips=a["ips"], nome=rotulo(a), fab=fabricante(a["mac"]), pn=a["pn"],
                protos=a["protos"], primeiro=a["primeiro"], ultimo=a["ultimo"], taxa=round(a["taxa"], 2),
                presente=ag - a["ultimo"] < PRESENTE_S)


def lista():
    ag = time.time()
    return dict(agora=ag, coletores=coletores, ativos=[publico(a, ag) for a in ativos.values()])


def ao_receber(c, u, m):
    try:
        _, col, tipo = m.topic.split("/")
        d = json.loads(m.payload)
        ag = time.time()
        with mx:
            if tipo == "status":
                ant = coletores.get(col, {}).get("online")
                coletores[col] = {**coletores.get(col, {}), **d, "ts": ag}
                if ant is not None and ant != d.get("online"):
                    evento("coletor", "", f"Coletor {col} " + ("voltou" if d.get("online") else "caiu"))
            elif tipo == "trafego":
                v = dict(ts=ag, coletor=col, qps=float(d["qps"]), bps=float(d["bps"]),
                         protos={str(k)[:12]: int(n) for k, n in d["protos"].items()})
                vivo.setdefault(col, deque(maxlen=300)).append(v)
                minuto.setdefault((int(ag // 60), col), []).append(v)
                difunde("trafego", v)
            elif tipo == "novo":
                ve(col, d)
            elif tipo == "ativos":
                for x in d["ativos"]:
                    ve(col, x)
                if d["parte"] == d["partes"]:
                    difunde("ativos", lista())
    except (ValueError, KeyError, TypeError, AttributeError) as e:
        print("mensagem ignorada", m.topic, repr(e), flush=True)


def rotina():
    """A cada 15 s: presença, quem saiu/voltou, agregados por minuto, limpeza."""
    while True:
        time.sleep(15)
        ag = time.time()
        with mx:
            ouvindo = any(v and ag - v[-1]["ts"] < 30 for v in vivo.values())
            for a in ativos.values():
                if ag - a["ultimo"] < PRESENTE_S:
                    db.execute("INSERT OR IGNORE INTO presenca VALUES(?,?)", (int(ag // SLOT), a["mac"]))
                    if not a["presente"]:
                        a["presente"] = 1
                        evento("voltou", a["mac"], f"{rotulo(a) or a['mac']} voltou ({a['ip']})")
                elif a["presente"] and ouvindo and ag - inicio > SAIU_S and ag - a["ultimo"] > SAIU_S:
                    a["presente"] = 0
                    evento("saiu", a["mac"], f"{rotulo(a) or a['mac']} sumiu ({a['ip']})")
                db.execute("INSERT OR REPLACE INTO ativo VALUES(?,?,?,?,?,?,?,?,?)",
                           (a["mac"], a["ip"], json.dumps(a["ips"]), a["nome"], a["pn"], json.dumps(a["protos"]),
                            a["primeiro"], a["ultimo"], a["presente"]))
            for k in [k for k in minuto if k[0] < int(ag // 60)]:
                vs = minuto.pop(k)
                ps = {}
                for v in vs:
                    for p, n in v["protos"].items():
                        ps[p] = ps.get(p, 0) + n
                db.execute("INSERT OR REPLACE INTO trafego VALUES(?,?,?,?,?)",
                           (*k, sum(v["qps"] for v in vs) / len(vs), sum(v["bps"] for v in vs) / len(vs), json.dumps(ps)))
            db.execute("DELETE FROM presenca WHERE slot<?", (int(ag // SLOT) - 30 * 144,))
            db.execute("DELETE FROM trafego WHERE minuto<?", (int(ag // 60) - 90 * 1440,))
            db.execute("DELETE FROM evento WHERE ts<?", (ag - 90 * 86400,))
            db.commit()


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def manda(self, b, ct="application/json; charset=utf-8", cod=200):
        self.send_response(cod)
        self.send_header("Content-Type", ct)
        self.send_header("Content-Length", str(len(b)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(b)

    def do_GET(self):
        p = self.path.split("?")[0]
        if p == "/":
            return self.manda(open(os.path.join(WWW, "index.html"), "rb").read(), "text/html; charset=utf-8")
        if p == "/api/estado":
            ag = time.time()
            with mx:
                d = lista()
                d["vivo"] = {c: list(v) for c, v in vivo.items()}
                d["eventos"] = [dict(ts=r[0], tipo=r[1], mac=r[2], txt=r[3]) for r in
                                db.execute("SELECT ts,tipo,mac,txt FROM evento ORDER BY id DESC LIMIT 60")]
                s1 = int(ag // SLOT)
                d["slot"], pres = s1, {}
                for s, m in db.execute("SELECT slot,mac FROM presenca WHERE slot>?", (s1 - 144,)):
                    pres.setdefault(m, []).append(s1 - s)
                d["presenca"] = pres
                d["desde"] = db.execute("SELECT min(slot) FROM presenca").fetchone()[0]
            return self.manda(json.dumps(d, ensure_ascii=False).encode())
        if p == "/api/saude":
            with mx:
                bom = any(v and time.time() - v[-1]["ts"] < 30 for v in vivo.values())
            return self.manda(b'{"ok":true}' if bom else b'{"ok":false}', cod=200 if bom else 503)
        if p == "/api/fluxo":
            q = queue.Queue(maxsize=200)
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Connection", "close")
            self.end_headers()
            self.close_connection = True
            clientes.add(q)
            try:
                while q in clientes:
                    try:
                        self.wfile.write(q.get(timeout=15))
                    except queue.Empty:
                        self.wfile.write(b": vivo\n\n")
                    self.wfile.flush()
            except OSError:
                pass
            finally:
                clientes.discard(q)
            return
        self.manda(b"{}", cod=404)

    def do_POST(self):
        if self.path != "/api/varrer" or self.headers.get("X-Painel") != "1":
            return self.manda(b"{}", cod=404)
        with mx:
            cols = [c for c, s in coletores.items() if s.get("online")]
        for c in cols:
            cli.publish(f"coletor/{c}/cmd", "varrer", qos=1)
        self.manda(json.dumps(dict(coletores=cols)).encode())


for l in open(os.path.join(DADOS, "oui.txt"), encoding="utf-8", errors="replace"):
    if l[:1] != "#" and len(l) > 7:
        fabricantes[l[:6]] = l[7:].strip()

cli = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="coletor-servidor")
cli.on_connect = lambda c, u, f, rc, p: c.subscribe([(f"coletor/+/{t}", 0) for t in ("status", "trafego", "ativos", "novo")])
cli.on_message = ao_receber
if os.environ.get("MQTT_USER"):
    cli.username_pw_set(os.environ["MQTT_USER"], os.environ.get("MQTT_PASS"))
cli.connect_async(os.environ.get("MQTT_HOST", "127.0.0.1"), int(os.environ.get("MQTT_PORT", "1883")), 30)
cli.loop_start()
threading.Thread(target=carrega_nomes, daemon=True).start()
threading.Thread(target=rotina, daemon=True).start()
s = ThreadingHTTPServer(("", int(os.environ.get("PORTA", "80"))), H)
s.daemon_threads = True
s.serve_forever()
