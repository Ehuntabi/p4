#!/usr/bin/env sh
#
# bin_con_version.sh — deja una copia del .bin con la VERSION en el nombre, para
# saber de un vistazo que imagen se lleva a la autocaravana.
#
# Lo llama CMakeLists.txt (target bin_con_version), asi que no hay que acordarse
# de ejecutarlo. A mano, por si acaso:
#     scripts/bin_con_version.sh build/joint_spl_145_control.bin
#
# La version es SIEMPRE un numero limpio "vX.Y" (o "vX.Y.Z" para los tags viejos
# de tres numeros): nunca "-dirty" ni "-N-g<hash>". Se saca del ultimo tag, y si
# el arbol tiene algo por encima (commits nuevos o cambios sin commitear) se le
# suma 0.1 al segundo numero, que es la regla que sigue tambien CMakeLists.txt
# para la version que va DENTRO del binario:
#     joint_spl_145_control_v2.5.bin    arbol justo en el tag v2.5
#     joint_spl_145_control_v2.6.bin    v2.5 + trabajo sin etiquetar todavia
#
# ── TRES COSAS QUE NO SE PUEDEN HACER (auditorias del 13-sep y 07-dic-2026) ──
# 1. NO fiarse de la version del arbol para nombrar el fichero que se lleva: un
#    parche aplicado sin commitear no dispara el reconfigure de CMake, asi que el
#    .bin puede seguir llevando la version VIEJA dentro mientras el arbol ya va
#    por la siguiente. Se detectaba, se avisaba... y se copiaba igual: el fichero
#    quedaba con un nombre que no era lo que llevaba dentro, y encima borraba el
#    bueno. Ahora, si no coinciden, no se copia a la carpeta de releases (eso es
#    cosa de release.sh) y la copia del build se nombra con lo que lleva DENTRO.
# 2. NO tumbar la compilacion: esto es un extra. Si falta python3, si git no da
#    version o si no se puede copiar, se avisa y se sigue (exit 0).
# 3. NO escribir NUNCA en ~/joint-releases (A6-01, auditoria del 07-dic-2026):
#    este script corre en cada build -- tambien en el de release.sh, antes de
#    que exista la Release -- y copiaba y borraba alli lo publicado. Esa carpeta
#    es SOLO de release.sh (paso 6c, con la Release ya publicada y verificada).
#    Aqui la copia con version se queda junto al .bin, en build/.
#
set -u

BIN="${1:?uso: $0 <ruta del .bin>}"
SRC_DIR="$(cd "$(dirname "$0")/.." && pwd)"

if [ ! -f "$BIN" ]; then
    echo "AVISO: no existe el binario '$BIN'; no hay copia con version" >&2
    exit 0
fi

# ── Version del arbol: el tag, o +0.1 si hay algo por encima ─────────────────
# Sin --always (un hash no es una version) y sin --dirty (la suciedad se mira
# aparte, para poder ignorar dependencies.lock, que se reescribe solo en cada
# build y no es un cambio del programa).
VER_DESCRITA="$(git -C "$SRC_DIR" describe --tags --match 'v*.*' 2>/dev/null || true)"
SUCIO="$(git -C "$SRC_DIR" status --porcelain --untracked-files=no -- . \
         ':(exclude)dependencies.lock' 2>/dev/null || true)"
AHEAD="$(printf '%s' "$VER_DESCRITA" | awk -F- '{ print (NF > 1) ? 1 : 0 }')"
[ -n "$SUCIO" ] && AHEAD=1

V_ARBOL="$(printf '%s' "$VER_DESCRITA" | awk -F- -v ahead="$AHEAD" '
    NF == 0 { exit }
    {
        tag = $1
        if (tag !~ /^v[0-9]+\.[0-9]+(\.[0-9]+)?$/) exit     # no hay version usable
        if (ahead == 1) { split(tag, p, "."); printf "%s.%d", p[1], p[2] + 1 }
        else            { print tag }
    }')"

# ── Version EMBEBIDA en el binario (la que vera el aparato en Acerca de) ─────
# Mismo campo que lee release.sh para verificar el release: la version del
# app_desc, que esta en el byte 0x20+16 de la imagen. Best-effort: sin python3
# esto no puede fallar, solo deja de comprobarse.
V_BIN=""
if command -v python3 >/dev/null 2>&1; then
    V_BIN="$(python3 - "$BIN" 2>/dev/null <<'PY'
import sys
try:
    with open(sys.argv[1], 'rb') as f:
        d = f.read(0x120)
    print(d[0x20 + 16:0x20 + 48].split(b'\x00')[0].decode('ascii', 'replace'))
except Exception:
    pass
PY
)"
fi
es_version() { printf '%s' "$1" | grep -Eq '^v[0-9]+\.[0-9]+(\.[0-9]+)?$'; }

# Arbol sin .git (la copia de scripts/build_p4.sh): git no da version, pero el
# binario SI la lleva dentro (CMake la saco de version.txt). Se usa esa, que es
# la verdad del fichero, en vez de quedarse sin copia con nombre.
if ! es_version "$V_ARBOL" && es_version "$V_BIN"; then
    V_ARBOL="$V_BIN"
fi
if ! es_version "$V_ARBOL"; then
    echo "AVISO: el arbol no da una version utilizable ('$VER_DESCRITA') y el" >&2
    echo "       binario tampoco ('$V_BIN'): no dejo copia con version." >&2
    exit 0
fi

# ── Copia junto al binario, en build/ ────────────────────────────────────────
# Se nombra con lo que LLEVA DENTRO (V_BIN) cuando se sabe; si no se ha podido
# leer, con la del arbol. Asi el nombre nunca miente sobre el contenido.
V_NOMBRE="$V_ARBOL"
DESAJUSTE=0
if es_version "$V_BIN" && [ "$V_BIN" != "$V_ARBOL" ]; then
    DESAJUSTE=1
    V_NOMBRE="$V_BIN"
fi

DIR="$(dirname "$BIN")"
OUT="$DIR/$(basename "$BIN" .bin)_${V_NOMBRE}.bin"
if cp "$BIN" "$OUT" 2>/dev/null; then
    echo "[bin] $OUT"
else
    echo "AVISO: no he podido dejar la copia con version en $DIR" >&2
    exit 0
fi

if [ "$DESAJUSTE" = "1" ]; then
    echo "AVISO: el binario lleva embebida '$V_BIN' y el arbol ya va por '$V_ARBOL'." >&2
    echo "       No toco la carpeta de releases: ese .bin no es lo que dice su version." >&2
    echo "       Rehaz la configuracion y compila otra vez:" >&2
    echo "           idf.py reconfigure && idf.py build" >&2
    exit 0
fi

# ── AQUI SE ACABA LO QUE HACE ESTE SCRIPT ────────────────────────────────────
# A6-01 (auditoria del 07-dic-2026): este script corre en CADA `idf.py build`
# (CMakeLists.txt: add_custom_target(bin_con_version ALL ...)), tambien dentro
# del build de release.sh. Antes, si el arbol estaba justo en un tag limpio
# (el estado normal despues de publicar), copiaba el .bin recien compilado a
# ~/joint-releases y BORRABA de ahi la version anterior: se pisaba lo publicado
# con un .bin que nadie podia descargar todavia y se quedaba sin la copia buena.
# Desde hoy ~/joint-releases lo escribe SOLO release.sh, en su paso 6c y despues
# de comprobar la Release y sus assets. La copia con version se queda en build/.
echo "[bin] ~/joint-releases no se toca: esa carpeta es solo de release.sh (copia publicada)." >&2
echo "[bin] el .bin de este build esta en: $OUT" >&2
exit 0
