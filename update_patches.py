#!/usr/bin/env python3
"""McPatch: genera catalog.json con los parches de Minecraft PS4 que publica Sony.

Para cada Title ID pide la lista de actualizaciones (la misma que usa orbispatches.com):
  http://gs-sec.ww.np.dl.playstation.net/plo/np/<ID>/<hash>/<ID>-ver.xml
  hash = HMAC-SHA256(clave, "np_" + ID) en hexadecimal.
Cada <package> trae version, size y manifest_url (un .json). El PKG completo esta en la misma
carpeta con el mismo nombre y extension .pkg; se comprueba con una peticion HEAD.
Los PKG se descargan directamente de los servidores de Sony; aqui solo se guardan los enlaces.

Uso:
  python3 update_patches.py                       # pide a Sony y actualiza catalog.json
  python3 update_patches.py --xml CUSA00744=a.xml # prueba sin red con un XML guardado
Las entradas buenas que ya estaban en catalog.json se conservan (historial de versiones).
Todo lo que contesta Sony se guarda en patches_debug.txt.
"""
import argparse, struct
import datetime
import hashlib
import hmac
import json
import os
import re
import sys
import urllib.error
import urllib.request
import xml.etree.ElementTree as ET

# Clave publica de la comunidad para la lista de actualizaciones de PS4.
KEY = "AD62E37F905E06BC19593142281C112CEC0E7EC3E97EFDCAEFCDBAAFA6378D84"
HOST = "http://gs-sec.ww.np.dl.playstation.net/plo/np"  # el https de Sony trae un certificado propio que Python rechaza

# Todas las versiones de Minecraft PS4 Edition (regiones).
TITLES = {
    "CUSA00744": "America",
    "CUSA00265": "Europa/Asia",
    "CUSA00283": "Japon",
}

CATALOG = os.path.join(os.path.dirname(os.path.abspath(__file__)), "catalog.json")
UA = {"User-Agent": "libhttp/9.00 (PlayStation 4)"}
DEBUG = []


def log(msg):
    print(msg)
    DEBUG.append(msg)


def ver_url(title_id):
    h = hmac.new(bytes.fromhex(KEY), ("np_" + title_id).encode(), hashlib.sha256).hexdigest()
    return "%s/%s/%s/%s-ver.xml" % (HOST, title_id, h, title_id)


def fetch(url):
    req = urllib.request.Request(url, headers=UA)
    with urllib.request.urlopen(req, timeout=30) as r:
        data = r.read()
    log("  GET %s -> %d bytes" % (url, len(data)))
    return data


def head_size(url):
    """Tamano en bytes si el archivo existe (HEAD). 0 = existe sin tamano. None = no existe. -1 = no se pudo comprobar."""
    req = urllib.request.Request(url, headers=UA, method="HEAD")
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            n = int(r.headers.get("Content-Length", "0") or 0)
            log("  HEAD %s -> %s, Content-Length %d" % (url, r.status, n))
            return n
    except urllib.error.HTTPError as e:
        log("  HEAD %s -> HTTP %s" % (url, e.code))
        return None
    except Exception as e:
        log("  HEAD %s -> %s" % (url, e))
        return -1


def short_ver(v):
    """'03.54' -> '3.54' (la app lo muestra grande)."""
    m = re.match(r"0*(\d+)\.(\d+)", v or "")
    return "%d.%02d" % (int(m.group(1)), int(m.group(2))) if m else (v or "")


def pkg_candidates(pkg):
    """URLs posibles del PKG completo de un <package>."""
    out = []
    u = pkg.attrib.get("url", "")
    if u:
        out.append(u)
    mu = pkg.attrib.get("manifest_url", "")
    if mu.endswith(".json"):
        out.append(mu[:-5] + ".pkg")
    return out


def manifest_pieces(pkg):
    """Si el .pkg directo no existe, mira el manifest (.json) y devuelve la URL de la unica pieza (si hay una sola)."""
    mu = pkg.attrib.get("manifest_url", "")
    if not mu:
        return []
    try:
        m = json.loads(fetch(mu).decode("utf-8", "replace"))
    except Exception as e:
        log("  manifest %s -> %s" % (mu, e))
        return []
    log("  manifest: %s" % json.dumps(m)[:1500])
    pieces = m.get("pieces") or []
    return [p["url"] for p in pieces if p.get("url")] if len(pieces) == 1 else []


def manifest_hash(pkg):
    """SHA-1 de la unica pieza del manifest (si el manifest lo trae); '' si no."""
    mu = pkg.attrib.get("manifest_url", "")
    if not mu:
        return ""
    try:
        m = json.loads(fetch(mu).decode("utf-8", "replace"))
    except Exception as e:
        log("  manifest %s -> %s" % (mu, e))
        return ""
    pieces = m.get("pieces") or []
    h = str(pieces[0].get("hashValue", "")).lower() if len(pieces) == 1 else ""
    log("  hash del manifest: %s (%d pieza/s)" % (h or "no hay", len(pieces)))
    return h if re.fullmatch(r"[0-9a-f]{40}", h) else ""


def sha1_of_url(url, expected_size):
    """Baja el PKG y calcula su SHA-1 (solo en GitHub Actions, una vez por version)."""
    h = hashlib.sha1()
    req = urllib.request.Request(url, headers=UA)
    got = 0
    with urllib.request.urlopen(req, timeout=120) as r:
        while True:
            b = r.read(1 << 20)
            if not b:
                break
            h.update(b)
            got += len(b)
    log("  descargado %d bytes (esperado %d)" % (got, expected_size))
    return h.hexdigest()


def parse(xml_bytes, title_id, region):
    """Entradas de catalogo de un -ver.xml: solo los <package> (los delta_info_set son parches delta, no sirven)."""
    root = ET.fromstring(xml_bytes)
    out = []
    for pkg in root.iter():
        if pkg.tag not in ("package", "hybrid_package"):
            continue
        ver = pkg.attrib.get("version", "")
        size = int(pkg.attrib.get("size", "0") or 0)
        ptype = pkg.attrib.get("type", "")
        sysver = pkg.attrib.get("system_ver", "")
        url = ""
        for cand in pkg_candidates(pkg) + manifest_pieces(pkg):
            n = head_size(cand)
            if n is None:
                continue
            if size and n > 0 and n != size:
                log("  (tamano distinto: HEAD %d, XML %d; se usa el de HEAD)" % (n, size))
            url = cand
            if n > 0:
                size = n  # el tamano real del archivo es el que comprueba la app
            break
        if not url:
            log("  %s %s: no se encontro el PKG completo" % (title_id, ver))
            continue
        extra = ""
        out.append({
            "id": "%s-%s" % (title_id, ver),
            "name": "Minecraft PS4 %s (%s)" % (short_ver(ver), region),
            "summary": "Parche %s %s de Minecraft PS4 Edition, %s (%s)%s." % (ver, ptype, region, title_id, extra),
            "file": url.split("?")[0].rsplit("/", 1)[-1],
            "url": url,
            "size": size,
            "author": region,
            "ver": short_ver(ver)[:11],
            "title_id": title_id,
            "_mh": manifest_hash(pkg),
        })
    return out


def good(e):
    """Descarta entradas viejas mal generadas (delta o sin version)."""
    return bool(e.get("ver")) and "-DP." not in e.get("url", "")


MANUAL = os.path.join(os.path.dirname(os.path.abspath(__file__)), "manual_patches.json")


def manual_entries():
    """Versiones antiguas que Sony ya no lista: se anaden a mano en manual_patches.json
    ([{"title_id": "CUSA00744", "ver": "3.50", "url": "http://gs2.ww.prod.dl.playstation.net/...pkg"}, ...])."""
    try:
        items = json.load(open(MANUAL, encoding="utf-8"))
    except (OSError, ValueError):
        return []
    out = []
    for m in items if isinstance(items, list) else []:
        tid, url, ver = m.get("title_id", ""), m.get("url", ""), str(m.get("ver", ""))
        if tid not in TITLES or not url.lower().endswith(".pkg") or not ver:
            log("manual_patches.json: entrada ignorada (falta title_id valido, ver o url .pkg): %s" % m)
            continue
        n = head_size(url)
        if n is None:
            log("manual %s %s: el enlace ya no existe, se omite" % (tid, ver))
            continue
        size = n if n > 0 else int(m.get("size", 0) or 0)
        region = TITLES[tid]
        out.append({
            "id": "%s-%s" % (tid, ver),
            "name": "Minecraft PS4 %s (%s)" % (short_ver(ver), region),
            "summary": "Parche %s de Minecraft PS4 Edition, %s (%s)." % (ver, region, tid),
            "file": url.split("?")[0].rsplit("/", 1)[-1],
            "url": url,
            "size": size,
            "author": region,
            "ver": short_ver(ver)[:11],
            "title_id": tid,
        })
    return out


ARCHIVE_BASE = "https://archive.org/download/minecraft-ps4-edition-patch-archive/"
ARCHIVE_FILES = """
EP4433-CUSA00265_00-MINECRAFTPS40000-A0100-V0102 EP4433-CUSA00265_00-MINECRAFTPS40000-A0148-V0101 EP4433-CUSA00265_00-MINECRAFTPS40000-A0150-V0100
EP4433-CUSA00265_00-MINECRAFTPS40000-A0153-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0154-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0166-V0100
EP4433-CUSA00265_00-MINECRAFTPS40000-A0167-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0168-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0170-V0100
EP4433-CUSA00265_00-MINECRAFTPS40000-A0173-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0174-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0175-V0100
EP4433-CUSA00265_00-MINECRAFTPS40000-A0176-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0177-V0101 EP4433-CUSA00265_00-MINECRAFTPS40000-A0178-V0100
EP4433-CUSA00265_00-MINECRAFTPS40000-A0179-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0181-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0183-V0100
EP4433-CUSA00265_00-MINECRAFTPS40000-A0184-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0185-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0188-V0100
EP4433-CUSA00265_00-MINECRAFTPS40000-A0189-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0190-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0191-V0100
EP4433-CUSA00265_00-MINECRAFTPS40000-A0192-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0193-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0194-V0100
EP4433-CUSA00265_00-MINECRAFTPS40000-A0195-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0199-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0203-V0101
EP4433-CUSA00265_00-MINECRAFTPS40000-A0206-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0207-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0213-V0101
EP4433-CUSA00265_00-MINECRAFTPS40000-A0216-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0223-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0233-V0100
EP4433-CUSA00265_00-MINECRAFTPS40000-A0234-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0235-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0241-V0100
EP4433-CUSA00265_00-MINECRAFTPS40000-A0242-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0265-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0267-V0100
EP4433-CUSA00265_00-MINECRAFTPS40000-A0278-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0310-V0100 EP4433-CUSA00265_00-MINECRAFTPS40000-A0326-V0100
JP0127-CUSA00283_00-MINECRAFTPS40000-A0100-V0100 JP0127-CUSA00283_00-MINECRAFTPS40000-A0115-V0101 JP0127-CUSA00283_00-MINECRAFTPS40000-A0122-V0103
JP0127-CUSA00283_00-MINECRAFTPS40000-A0125-V0101 JP0127-CUSA00283_00-MINECRAFTPS40000-A0128-V0101 JP0127-CUSA00283_00-MINECRAFTPS40000-A0131-V0101
JP0127-CUSA00283_00-MINECRAFTPS40000-A0137-V0100 JP0127-CUSA00283_00-MINECRAFTPS40000-A0139-V0100 JP0127-CUSA00283_00-MINECRAFTPS40000-A0195-V0100
OPOISSO893-EP4433-CUSA00265_00-MINECRAFTPS40000-A0262-V0100 OPOISSO893-EP4433-CUSA00265_00-MINECRAFTPS40000-A0264-V0100
OPOISSO893-EP4433-CUSA00265_00-MINECRAFTPS40000-A0266-V0100 OPOISSO893-EP4433-CUSA00265_00-MINECRAFTPS40000-A0272-V0100
OPOISSO893-EP4433-CUSA00265_00-MINECRAFTPS40000-A0292-V0100 OPOISSO893-EP4433-CUSA00265_00-MINECRAFTPS40000-A0300-V0100
OPOISSO893-EP4433-CUSA00265_00-MINECRAFTPS40000-A0305-V0100 OPOISSO893-EP4433-CUSA00265_00-MINECRAFTPS40000-A0312-V0100
OPOISSO893-EP4433-CUSA00265_00-MINECRAFTPS40000-A0327-V0100 OPOISSO893-EP4433-CUSA00265_00-MINECRAFTPS40000-A0336-V0100
UP4433-CUSA00744_00-MINECRAFTPS40000-A0100-V0100 UP4433-CUSA00744_00-MINECRAFTPS40000-A0116-V0100 UP4433-CUSA00744_00-MINECRAFTPS40000-A0125-V0101
UP4433-CUSA00744_00-MINECRAFTPS40000-A0131-V0101 UP4433-CUSA00744_00-MINECRAFTPS40000-A0155-V0100 UP4433-CUSA00744_00-MINECRAFTPS40000-A0167-V0100
UP4433-CUSA00744_00-MINECRAFTPS40000-A0195-V0100
""".split()


def range_get(url, a, b):
    req = urllib.request.Request(url, headers=dict(UA, Range="bytes=%d-%d" % (a, b)))
    with urllib.request.urlopen(req, timeout=60) as r:
        return r.read()


def pkg_sysver(url):
    """Lee el param.sfo del PKG (solo unos KB) y devuelve el sistema PS4 minimo, p.ej. '14.04'. '' si no se pudo."""
    try:
        head = range_get(url, 0, 0x40000 - 1)
        if head[:4] != b"\x7fCNT":
            return ""
        cnt = struct.unpack(">I", head[0x10:0x14])[0]
        tab = struct.unpack(">I", head[0x18:0x1C])[0]
        for i in range(cnt):
            eid, _fn, _f1, _f2, off, size = struct.unpack(">IIIIII", head[tab + i * 32: tab + i * 32 + 24])
            if eid == 0x1000:
                sfo = head[off:off + size] if off + size <= len(head) else range_get(url, off, off + size - 1)
                kt, dt, n = struct.unpack("<III", sfo[8:20])
                for k in range(n):
                    ko, fmt, ln, mx, do = struct.unpack("<HHIII", sfo[20 + k * 16: 36 + k * 16])
                    name = sfo[kt + ko: sfo.index(b"\0", kt + ko)].decode()
                    if name == "SYSTEM_VER":
                        v = struct.unpack("<I", sfo[dt + do: dt + do + 4])[0]
                        return "%x.%02x" % (v >> 24, (v >> 16) & 0xFF)
        return ""
    except Exception as e:
        log("  pkg_sysver %s -> %s" % (url, e))
        return ""


def archive_entries(have_ids):
    out = []
    for base in ARCHIVE_FILES:
        m = re.search(r"(CUSA\d{5})_00-MINECRAFTPS40000-A(\d{2})(\d{2})-V", base)
        if not m or m.group(1) not in TITLES:
            continue
        tid = m.group(1)
        ver = "%d.%s" % (int(m.group(2)), m.group(3))
        eid = "%s-%s" % (tid, ver)
        if eid in have_ids:
            continue
        url = ARCHIVE_BASE + base + ".pkg"
        n = head_size(url)
        if not n or n < 1000:
            log("archive %s: no disponible (%s)" % (base, n))
            continue
        have_ids.add(eid)
        region = TITLES[tid]
        out.append({
            "id": eid,
            "name": "Minecraft PS4 %s (%s)" % (ver, region),
            "summary": "Parche %s de Minecraft PS4 Edition, %s (%s)." % (ver, region, tid),
            "file": base + ".pkg",
            "url": url,
            "size": n,
            "author": region,
            "ver": ver,
            "title_id": tid,
        })
    return out


def save_debug():
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "patches_debug.txt")
    with open(path, "w", encoding="utf-8") as f:
        f.write("Ultima ejecucion: %s UTC\n" % datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"))
        f.write("\n".join(DEBUG) + "\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--xml", action="append", default=[], help="CUSAxxxxx=archivo.xml (prueba sin red)")
    args = ap.parse_args()
    local = dict(a.split("=", 1) for a in args.xml)

    try:
        old = json.load(open(CATALOG, encoding="utf-8"))
        if not isinstance(old, list):
            old = []
    except (OSError, ValueError):
        old = []
    by_url = {e["url"]: e for e in old if e.get("url") and good(e)}

    today = datetime.date.today().isoformat()
    got, failed = 0, []
    for tid, region in TITLES.items():
        try:
            if tid in local:
                data = open(local[tid], "rb").read()
            else:
                url = ver_url(tid)
                log("Pidiendo %s" % url)
                data = fetch(url)
            log("  XML completo: %s" % data.decode("utf-8", "replace")[:6000])
            entries = parse(data, tid, region)
        except Exception as e:  # sin respuesta, 404 (el juego no tiene parches), XML raro...
            log("AVISO %s (%s): %s" % (tid, region, e))
            failed.append(tid)
            continue
        log("%s (%s): %d parche(s)" % (tid, region, len(entries)))
        for e in entries:
            prev = by_url.get(e["url"])
            e["upd"] = prev.get("upd", today) if prev else today
            mh = e.pop("_mh", "")
            if prev and prev.get("sha1"):
                e["sha1"] = prev["sha1"]  # ya comprobado en una ejecucion anterior
            elif mh and not local:
                try:
                    real = sha1_of_url(e["url"], e["size"])
                    if real == mh:
                        e["sha1"] = real
                        log("  %s %s: SHA-1 comprobado (%s)" % (tid, e["ver"], real))
                    else:
                        log("  %s %s: el SHA-1 del manifest NO coincide con el archivo (manifest %s, archivo %s); la app solo comprobara el tamano" % (tid, e["ver"], mh, real))
                except Exception as ex:
                    log("  %s %s: no se pudo calcular el SHA-1: %s" % (tid, e["ver"], ex))
            by_url[e["url"]] = e
            got += 1

    for e in manual_entries():
        prev = by_url.get(e["url"])
        e["upd"] = prev.get("upd", today) if prev else today
        by_url[e["url"]] = e
        log("manual %s %s: ok" % (e["title_id"], e["ver"]))

    have = {e["id"] for e in by_url.values()}
    for e in archive_entries(have):
        prev = by_url.get(e["url"])
        e["upd"] = prev.get("upd", today) if prev else today
        by_url[e["url"]] = e
        log("archivo %s %s: ok (%d bytes)" % (e["title_id"], e["ver"], e["size"]))

    # sistema PS4 minimo de cada parche (se lee una sola vez y se guarda)
    for e in by_url.values():
        if not e.get("fw"):
            fw = pkg_sysver(e["url"]) if not local else ""
            if fw:
                e["fw"] = fw
                log("  %s %s requiere sistema PS4 %s" % (e["title_id"], e["ver"], fw))

    # version de Minecraft de cada parche, solo si esta en mc_versions.json ({"3.54": "1.21.0"}; tambien vale "CUSA00744-3.54")
    try:
        mcv = json.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "mc_versions.json"), encoding="utf-8"))
    except (OSError, ValueError):
        mcv = {}
    for e in by_url.values():
        v = mcv.get(e["id"]) or mcv.get(e.get("ver", ""))
        if v:
            e["mc"] = str(v)[:15]
        else:
            e.pop("mc", None)

    save_debug()
    order = list(TITLES)  # America, Europa/Asia, Japon; dentro de cada region, la version mas nueva primero
    catalog = sorted(by_url.values(), key=lambda e: [float(x) if x.replace(".", "", 1).isdigit() else 0.0 for x in [e.get("ver", "0")]][0], reverse=True)
    catalog.sort(key=lambda e: order.index(e["title_id"]) if e.get("title_id") in order else 99)
    with open(CATALOG, "w", encoding="utf-8") as f:
        json.dump(catalog, f, ensure_ascii=False, indent=1)
        f.write("\n")
    print("catalog.json: %d entradas" % len(catalog))
    if not got:
        print("ERROR: no se obtuvo ningun parche nuevo (ver patches_debug.txt).", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
