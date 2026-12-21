#!/usr/bin/env python3
"""McPatch: genera catalog.json con los parches de Minecraft PS4 que publica Sony.

Para cada Title ID pide la lista de actualizaciones (la misma que usa orbispatches.com):
  https://gs-sec.ww.np.dl.playstation.net/plo/np/<ID>/<hash>/<ID>-ver.xml
  hash = HMAC-SHA256(clave, "np_" + ID) en hexadecimal.
Los PKG se descargan directamente de los servidores de Sony; aqui solo se guardan los enlaces.

Uso:
  python3 update_patches.py                       # pide a Sony y actualiza catalog.json
  python3 update_patches.py --xml CUSA00744=a.xml # prueba sin red con un XML guardado
Las entradas que ya estaban en catalog.json se conservan (asi se acumula el historial de versiones).
"""
import argparse
import datetime
import hashlib
import hmac
import json
import os
import re
import sys
import urllib.request
import xml.etree.ElementTree as ET

# Clave publica de la comunidad para la lista de actualizaciones de PS4.
KEY = "AD62E37F905E06BC19593142281C112CEC0E7EC3E97EFDCAEFCDBAAFA6378D84"
HOST = "https://gs-sec.ww.np.dl.playstation.net/plo/np"

# Todas las versiones de Minecraft PS4 Edition (regiones).
TITLES = {
    "CUSA00744": "America",
    "CUSA00265": "Europa/Asia",
    "CUSA00283": "Japon",
}

CATALOG = os.path.join(os.path.dirname(os.path.abspath(__file__)), "catalog.json")


def ver_url(title_id):
    h = hmac.new(bytes.fromhex(KEY), ("np_" + title_id).encode(), hashlib.sha256).hexdigest()
    return "%s/%s/%s/%s-ver.xml" % (HOST, title_id, h, title_id)


DEBUG = []  # se guarda en patches_debug.txt para poder ver que contesto Sony


def log(msg):
    print(msg)
    DEBUG.append(msg)


def fetch(url):
    """Prueba https y luego http. Devuelve los bytes de la respuesta o lanza el ultimo error."""
    last = None
    for u in (url, url.replace("https://", "http://", 1)):
        req = urllib.request.Request(u, headers={"User-Agent": "libhttp/9.00 (PlayStation 4)"})
        try:
            with urllib.request.urlopen(req, timeout=30) as r:
                data = r.read()
                log("  %s -> HTTP %s, %d bytes" % (u, r.status, len(data)))
                log("  inicio: %r" % data[:600])
                return data
        except Exception as e:
            log("  %s -> %s" % (u, e))
            last = e
    raise last


def short_ver(v):
    """'01.69' -> '1.69' (la app lo usa para agrupar por version)."""
    m = re.match(r"0*(\d+)\.(\d+)", v or "")
    return "%d.%02d" % (int(m.group(1)), int(m.group(2))) if m else (v or "")


def parse(xml_bytes, title_id, region):
    """Devuelve las entradas de catalogo de un -ver.xml. Acepta cualquier elemento con atributos url y version."""
    root = ET.fromstring(xml_bytes)
    out = []
    for el in root.iter():
        url = el.attrib.get("url", "")
        if not url or ".pkg" not in url.lower():
            continue
        ver = el.attrib.get("version", "")
        size = int(el.attrib.get("size", "0") or 0)
        fname = url.split("?")[0].rsplit("/", 1)[-1]
        sysver = el.attrib.get("system_ver", "")
        extra = ""
        if sysver.isdigit():
            n = int(sysver)
            extra = " - firmware minimo %d.%02d" % ((n >> 24) & 0xFF, (n >> 16) & 0xFF)
        out.append({
            "id": "%s-%s" % (title_id, ver or fname),
            "name": "Minecraft PS4 %s (%s)" % (short_ver(ver), region),
            "summary": "Parche %s de Minecraft PS4 Edition, %s (%s)%s." % (ver, region, title_id, extra),
            "file": fname,
            "url": url,
            "size": size,
            "author": region,
            "ver": short_ver(ver)[:11],
            "title_id": title_id,
        })
    return out


def save_debug():
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "patches_debug.txt")
    with open(path, "w", encoding="utf-8") as f:
        f.write("Ultima ejecucion: %s\n" % datetime.datetime.utcnow().isoformat(timespec="seconds"))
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
    by_url = {e.get("url"): e for e in old if e.get("url")}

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
            entries = parse(data, tid, region)
        except Exception as e:  # sin respuesta, 404 (el juego no tiene parches), XML raro...
            log("AVISO %s (%s): %s" % (tid, region, e))
            failed.append(tid)
            continue
        log("%s (%s): %d parche(s)" % (tid, region, len(entries)))
        for e in entries:
            prev = by_url.get(e["url"])
            e["upd"] = prev.get("upd", today) if prev else today
            by_url[e["url"]] = e
            got += 1

    save_debug()
    if not got and failed:
        print("ERROR: no se obtuvo ningun parche; catalog.json queda como estaba.", file=sys.stderr)
        return 1

    def key(e):
        return (e.get("title_id", ""), e.get("ver", ""))

    catalog = sorted(by_url.values(), key=key)
    catalog.sort(key=lambda e: e.get("upd", ""), reverse=True)
    with open(CATALOG, "w", encoding="utf-8") as f:
        json.dump(catalog, f, ensure_ascii=False, indent=1)
        f.write("\n")
    print("catalog.json: %d entradas" % len(catalog))
    return 0


if __name__ == "__main__":
    sys.exit(main())
