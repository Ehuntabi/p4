#!/usr/bin/env bash
#
# aplicar_parche_esp_hosted.sh — aplica a esp_hosted los parches de
# patches/esp_hosted/ (componente gestionado, NO el ESP-IDF).
#
# POR QUE EXISTE (12-dic-2026): en la P4, la RAM interna DMA-capaz es la que
# comparten la SD, la camara y la radio. esp_hosted pide el buffer de cada
# paquete del SDIO (MAX_SDIO_BUFFER_SIZE = 15.872 B) con MALLOC_CAP_DMA, o sea
# RAM interna; con dos en vuelo (una rafaga o un reintento atascado) ya no
# queda ni para el temporal de 4 KB del driver de la SD y las lecturas fallan
# con "allocate_dma_buf: not enough mem, err=0x101". Se reprodujo en banco con
# la v5.80 navegando por Ajustes (arbitraje de la SD del 12-dic-2026).
#
# El parche hace que esos buffers prefieran PSRAM (la P4 SI hace DMA desde
# ahi), alineados a linea de cache como exige el SDMMC, y que caigan a RAM
# interna si no hay: el comportamiento de antes. Es el mismo criterio que ya
# usa la variante alineada para el staging de RX y el agregado de TX.
#
# POR QUE UN SCRIPT Y NO UN COMMIT DEL COMPONENTE: managed_components/ esta en
# .gitignore (lo baja el gestor de componentes en cada arbol limpio), asi que un
# cambio a mano alli no llega ni al repo ni al CI. Los parches viven en
# patches/esp_hosted/ y este script los aplica de forma IDEMPOTENTE en todos los
# caminos que compilan: release.sh, scripts/verificar_todo.sh, build_p4.sh y el
# CI. Si el componente cambia de version y el parche ya no aplica, el script
# FALLA (y el CI se pone en rojo) en vez de publicar un firmware sin el arreglo.
#
# Uso:
#   ./scripts/aplicar_parche_esp_hosted.sh            # proyecto = este repo
#   ./scripts/aplicar_parche_esp_hosted.sh /ruta/proyecto
#
# Necesita IDF_PATH (fuentea el export.sh del IDF antes), sobre todo si tiene
# que bajar el componente con `idf.py reconfigure`.
#
set -euo pipefail

AQUI="$(cd "$(dirname "$0")/.." && pwd)"
PROYECTO="${1:-$AQUI}"
PROYECTO="$(cd "$PROYECTO" && pwd)"

PATCH_DIR="$AQUI/patches/esp_hosted"
COMP="$PROYECTO/managed_components/espressif__esp_hosted"
FICHERO="$COMP/port/os/idf/src/eh_host_port_dma.c"

# Sin parches de esp_hosted no hay nada que hacer: salir en verde.
if [ ! -d "$PATCH_DIR" ]; then
    echo "[i] no hay parches de esp_hosted en $PATCH_DIR: nada que hacer"
    exit 0
fi
shopt -s nullglob
PARCHES=( "$PATCH_DIR"/*.patch )
if [ ${#PARCHES[@]} -eq 0 ]; then
    echo "[i] $PATCH_DIR esta vacio: nada que hacer"
    exit 0
fi

if ! command -v patch >/dev/null 2>&1; then
    echo "ERROR: no esta 'patch'. Instalalo (apt install patch) y repite." >&2
    exit 1
fi

# El componente solo existe despues de que el gestor de componentes resuelva
# dependencies.lock. En un arbol recien clonado (o en el CI) todavia no esta:
# se baja con un reconfigure, que no compila nada.
if [ ! -f "$FICHERO" ]; then
    if [ -z "${IDF_PATH:-}" ] || ! command -v idf.py >/dev/null 2>&1; then
        echo "ERROR: falta managed_components/espressif__esp_hosted y no tengo IDF_PATH/idf.py" >&2
        echo "       para bajarlo. Fuentea \$HOME/.espressif/esp-idf-5.5.6/export.sh." >&2
        exit 1
    fi
    LOG="$(mktemp)"
    echo "[..] esp_hosted no esta descargado: idf.py reconfigure (solo resuelve dependencias)"
    if ! ( cd "$PROYECTO" && idf.py reconfigure ) >"$LOG" 2>&1; then
        echo "ERROR: idf.py reconfigure fallo; ultimas lineas:" >&2
        tail -20 "$LOG" >&2
        rm -f "$LOG"
        exit 1
    fi
    rm -f "$LOG"
    if [ ! -f "$FICHERO" ]; then
        echo "ERROR: reconfigure termino pero sigue sin estar esp_hosted en $COMP" >&2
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
            echo "[ok] parche aplicado a esp_hosted: $nombre"
        else
            echo "ERROR: $nombre paso el dry-run pero fallo al aplicarse." >&2
            fallo=1
        fi
    elif patch -p1 -d "$COMP" --batch --fuzz=0 --reverse --dry-run < "$PARCHE" >/dev/null 2>&1; then
        echo "[ok] esp_hosted ya lleva $nombre"
    else
        echo "ERROR: $nombre no aplica a esp_hosted (ni esta ya puesto)." >&2
        echo "       Componente: $COMP" >&2
        echo "       Si se ha subido de version esp_hosted, revisa patches/esp_hosted/." >&2
        fallo=1
    fi
done

if [ "$fallo" -ne 0 ]; then
    exit 1
fi
exit 0
