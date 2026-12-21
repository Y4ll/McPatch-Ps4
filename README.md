# McPatch para PS4 (homebrew)

App PKG para PS4 con jailbreak que lista los **parches de Minecraft PS4 Edition** (todas las regiones:
`CUSA00744` América, `CUSA00265` Europa/Asia, `CUSA00283` Japón) y los baja a `/data/pkg`.
Después los instalas desde **Debug Settings > Package Installer**. Está basada en McStore.

```
Sony (lista de parches) --> GitHub Actions (update_patches.py) --> catalog.json en este repo
PS4 (McPatch) --HTTPS--> raw.githubusercontent.com/Y4ll/PatchHub-Ps4/main/catalog.json
PS4 (McPatch) --HTTP---> servidores de Sony (descarga del .pkg)
```

Los PKG no se guardan en este repo: se descargan directo de los servidores de Sony.

## Cómo funciona
- `update_patches.py` pide a Sony `https://gs-sec.ww.np.dl.playstation.net/plo/np/<ID>/<hash>/<ID>-ver.xml`
  (hash = HMAC-SHA256 de `np_<ID>`), saca versión, tamaño y enlace de cada parche y escribe `catalog.json`.
  Conserva lo que ya estaba, así se acumula el historial de versiones.
- `.github/workflows/patches.yml` lo ejecuta cada día, a mano o al cambiar el script.
- `.github/workflows/build.yml` compila el PKG con OpenOrbis al subir código de `app/` a `main`
  y deja `McPatch.pkg` + `app_update.json` en el repo (en la app, **L3** busca una versión nueva).

## Estado de las pruebas
- La app compila en PC con la plataforma simulada (`tools/host_test/platform_host.cpp`).
- El script se probó con un XML de ejemplo. **Sony no se pudo consultar desde el entorno de desarrollo:**
  la primera ejecución de `patches.yml` dirá si el formato real coincide (ver el registro en Actions).
- **El PKG no se ha probado en una consola real.** Si el compilador marca algo de API, será en `app/src/platform_ps4.cpp`.

## Uso en la PS4
Mismos controles que McStore: **X** abre el detalle y descarga, **Options** recarga el catálogo, **Triángulo** ajustes.
Los `.pkg` quedan en `/data/pkg`; el parche debe ser del mismo Title ID/región que tu juego.

## Versiones antiguas
Sony solo publica la versión más reciente de cada región. `update_patches.py` conserva en `catalog.json` las que ya vio,
así el historial crece solo. Para añadir una versión vieja, pon su enlace en `manual_patches.json`:
`[{"title_id": "CUSA00744", "ver": "03.50", "url": "http://gs2.ww.prod.dl.playstation.net/.../archivo.pkg"}]`
y ejecuta **Actualizar parches**. El script comprueba que el enlace exista antes de guardarlo.
