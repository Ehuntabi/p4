#!/usr/bin/env bash
#
# aplicar_parche_esp_video.sh — mete en esp_video los parches de
# patches/esp_video/ y comprueba que el componente lleva el arreglo del CSI que
# necesita esta placa (es un componente gestionado, NO el ESP-IDF).
#
# HISTORIA
#
# 01-dic-2026: nace para parchear esp_video 2.5.0. La camara OV02C10 no arrancaba
# en la P4 de pruebas (rev v1.3): el componente, en su rama de chips viejos
# (IDF < 6.0), pedia al puente CSI una conversion RAW10 -> RGB565 que el driver
# de IDF 5.5.6 rechaza en chips anteriores a v3.0:
#
#   E CSI: esp_cam_new_csi_ctlr(207): failed to configure format conversion
#   E csi_video: csi_video_start(444): failed to start CSI ctlr
#   E camera: stream: STREAMON falla   -> /snapshot 503
#
# 09-dic-2026: esp_video 2.6.0 TRAE EL ARREGLO DE SERIE (issue #98 de
# esp-video-components): la guarda pasa de "IDF < 6.0.0" a "IDF < 5.5.6", asi
# que con el IDF de este proyecto (5.5.6) el CSI va en bypass, igual que ya
# hacia la rama nueva. Por eso el parche de la 2.5.0 ya no existe: este script
# ahora COMPRUEBA el arreglo en vez de aplicarlo, y sigue siendo el que se pone
# en rojo si alguien baja esp_video a una version sin el.
#
# POR QUE UN SCRIPT Y NO UN COMMIT DEL COMPONENTE: managed_components/ esta en
# .gitignore (lo baja el gestor de componentes en cada arbol limpio), asi que un
# cambio a mano alli no llega ni al repo ni al CI. Los parches viven en
# patches/esp_video/ y este script los aplica de forma IDEMPOTENTE en todos los
# caminos que compilan: release.sh, scripts/verificar_todo.sh, build_p4.sh y el
# CI. Si el componente cambia de version y el parche o el arreglo ya no estan, el
# script FALLA (y el CI se pone en rojo) en vez de publicar un firmware con la
# camara rota.
#
# Uso:
#   ./scripts/aplicar_parche_esp_video.sh            # proyecto = este repo
#   ./scripts/aplicar_parche_esp_video.sh /ruta/proyecto
#
# Necesita IDF_PATH (fuentea el export.sh del IDF antes), sobre todo si tiene
# que bajar el componente con `idf.py reconfigure`.
#
set -euo pipefail

AQUI="$(cd "$(dirname "$0")/.." && pwd)"
PROYECTO="${1:-$AQUI}"
PROYECTO="$(cd "$PROYECTO" && pwd)"

PATCH_DIR="$AQUI/patches/esp_video"
COMP="$PROYECTO/managed_components/espressif__esp_video"
ARCHIVO_CSI="$COMP/src/device/esp_video_csi_format.c"

# Sin parches de esp_video no hay nada que aplicar, pero SI hay que comprobar el
# arreglo del CSI: no se sale antes de tiempo (antes se salia y por eso este
# script no vigilaba nada desde que el arreglo entro en el componente).
shopt -s nullglob
PARCHES=( "$PATCH_DIR"/*.patch )

if [ ${#PARCHES[@]} -gt 0 ] && ! command -v patch >/dev/null 2>&1; then
    echo "ERROR: no esta 'patch' y hay parches pendientes en $PATCH_DIR." >&2
    echo "       Instalalo (apt install patch) y repite." >&2
    exit 1
fi

# El componente solo existe despues de que el gestor de componentes resuelva
# dependencies.lock. En un arbol recien clonado (o en el CI) todavia no esta:
# se baja con un reconfigure, que no compila nada.
if [ ! -f "$ARCHIVO_CSI" ]; then
    if [ -z "${IDF_PATH:-}" ] || ! command -v idf.py >/dev/null 2>&1; then
        echo "ERROR: falta managed_components/espressif__esp_video y no tengo IDF_PATH/idf.py" >&2
        echo "       para bajarlo. Fuentea \$HOME/.espressif/esp-idf-5.5.6/export.sh." >&2
        exit 1
    fi
    LOG="$(mktemp)"
    echo "[..] esp_video no esta descargado: idf.py reconfigure (solo resuelve dependencias)"
    if ! ( cd "$PROYECTO" && idf.py reconfigure ) >"$LOG" 2>&1; then
        echo "ERROR: idf.py reconfigure fallo; ultimas lineas:" >&2
        tail -20 "$LOG" >&2
        rm -f "$LOG"
        exit 1
    fi
    rm -f "$LOG"
    if [ ! -f "$ARCHIVO_CSI" ]; then
        echo "ERROR: reconfigure termino pero sigue sin estar esp_video en $COMP" >&2
        exit 1
    fi
fi

fallo=0
for PARCHE in "${PARCHES[@]}"; do
    nombre="$(basename "$PARCHE")"
    # 1) Si ya esta puesto, el dry-run directo falla y el inverso pasa.
    # 2) Si aplica, dry-run directo pasa.
    # 3) Si ni una cosa ni la otra, el componente ha cambiado: error.
    if patch -p1 -d "$COMP" --batch --fuzz=0 --forward --dry-run < "$PARCHE" >/dev/null 2>&1; then
        if patch -p1 -d "$COMP" --batch --fuzz=0 --forward --no-backup-if-mismatch < "$PARCHE"; then
            echo "[ok] parche aplicado a esp_video: $nombre"
        else
            echo "ERROR: $nombre paso el dry-run pero fallo al aplicarse." >&2
            fallo=1
        fi
    elif patch -p1 -d "$COMP" --batch --fuzz=0 --reverse --dry-run < "$PARCHE" >/dev/null 2>&1; then
        echo "[ok] esp_video ya lleva $nombre"
    else
        echo "ERROR: $nombre no aplica a esp_video (ni esta ya puesto)." >&2
        echo "       Componente: $COMP" >&2
        echo "       Si se ha subido de version esp_video, revisa patches/esp_video/." >&2
        fallo=1
    fi
done

# ---- El arreglo del CSI tiene que estar, venga del componente o de un parche ---
#
# Lo que se comprueba es la guarda del componente: con IDF >= 5.5.6 el formato
# de entrada del CSI es el que entrega el ISP (bypass). Si esa guarda no esta,
# esta placa (P4 rev < v3.0) pide una conversion que su puente CSI no hace.
VERSION_VIDEO="$(sed -n 's/^version: *//p' "$COMP/idf_component.yml" | head -1)"
VERSION_VIDEO="${VERSION_VIDEO:-desconocida}"
if grep -q 'ESP_IDF_VERSION_VAL(5, 5, 6)' "$ARCHIVO_CSI"; then
    echo "[ok] esp_video $VERSION_VIDEO lleva el arreglo del CSI (IDF >= 5.5.6 -> ISP en bypass)"
else
    echo "ERROR: esp_video $VERSION_VIDEO NO lleva el arreglo del CSI (issue #98)." >&2
    echo "       Con la P4 rev < v3.0 la camara daria 'failed to configure format" >&2
    echo "       conversion' -> STREAMON falla -> /snapshot 503." >&2
    echo "       O se vuelve a una version con el arreglo, o se mete un parche en" >&2
    echo "       patches/esp_video/ (y se documenta en patches/LEEME.md)." >&2
    fallo=1
fi

if [ "$fallo" -ne 0 ]; then
    exit 1
fi
exit 0
