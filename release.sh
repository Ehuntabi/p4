#!/usr/bin/env bash
#
# release.sh — prepara un release de "Joint SPL 145 Control".
#
# Uso:  ./release.sh [X.Y] ["mensaje del tag"]
#   ej: ./release.sh 1.12
#       ./release.sh 1.13 "Añade gráfico de consumo"
#       ./release.sh                      <- coge el último tag +0.1 (v2.5 -> v2.6)
#
# Qué hace (SÍ publica: sube código+tag y crea la Release en GitHub):
#   1. Comprueba que no hay cambios sin commitear.
#   2. Crea el tag anotado vX.Y sobre el commit actual.
#   3. Build LIMPIO forzando la regeneración de la versión/fecha (esquiva el
#      gotcha de ESP-IDF por el que el About mostraba una versión/fecha vieja).
#   4. Genera la imagen fusionada lista para el release.
#   5. Verifica que la versión embebida coincide con el tag.
#   6. Sube código y tag, y publica la Release en GitHub con el binario (esto
#      antes había que copiarlo y pegarlo a mano -- por eso la última Release
#      publicada llevaba tres semanas de retraso sobre el tag real, visto el
#      24-ago-2026, ver el comentario del paso 6 mas abajo).
#      Sin 'gh' no se publica: se exige ANTES de crear el tag (paso 0b), y al
#      final se comprueba que la Release tenga su .bin de verdad (paso 6b).
#
# La versión que se ve en la pantalla (Ajustes → Acerca de) sale sola de este
# tag: no hay que editar ningún número en el código.
#
set -euo pipefail
cd "$(dirname "$0")"

REPO="Ehuntabi/p4"
# OJO: esto apuntaba a esp-idf-5.4 y por ahi se colaron las publicaciones de la
# v2.37 a la v2.43: el CI compilaba con 5.5.5 (correcto entonces) pero los .bin
# que se publicaban los hace ESTE script, y salian con IDF 5.4.4 y el esp_video
# viejo (el arbol build/ arrastraba objetos de 5.4 y no se recompilaba el
# componente). Detectado el 22-sep-2026 al ver que el About de la placa decia
# 5.4.4.
# A12-02 (auditoria del 29-nov-2026): el CI compila con 5.5.7, asi que ESTE
# script tiene que usar el MISMO 5.5.7 de aqui abajo. El esp-idf-5.5 que sigue
# instalado es un 5.5.5 real: con el default viejo, el proximo release sin
# IDF_EXPORT bajaba de IDF en silencio.
# Ademas de corregir la ruta, mas abajo se COMPRUEBA la version dentro del .bin
# antes de publicar: si no coincide, aborta.
IDF_EXPORT="${IDF_EXPORT:-$HOME/.espressif/esp-idf-5.5.7/export.sh}"
APP_BIN="build/joint_spl_145_control.bin"
# Variante para la placa nueva: P4 rev>=3.0 (v3.2) + panel V2. Se compila en
# otro arbol porque el sdkconfig es mutuamente excluyente con el de la antigua.
V2_BUILD="build_rev3_v2"
V2_SDKCONFIG="$PWD/sdkconfig.rev3_v2"
APP_BIN_V2="$V2_BUILD/joint_spl_145_control.bin"
# Directorio unico de releases (firmware P4 + app Flutter): solo la ULTIMA
# version de cada uno, para no liarse entre varios .bin/.apk sueltos por el
# home. Las versiones viejas se borran de aqui en el paso 4, no se acumulan.
RELDIR="$HOME/joint-releases"

# ── 0) argumentos ────────────────────────────────────────────────────────────
VER_IN="${1:-}"
if [ -z "$VER_IN" ]; then
  # Sin argumento: la siguiente version es el ultimo tag +0.1, que es la misma
  # regla que usa el build (nada de "-dirty"). Asi publicar la tanda de trabajo
  # que ya esta en el arbol no depende de acordarse del numero.
  ULTIMO_TAG="$(git describe --tags --abbrev=0 --match 'v*.*' 2>/dev/null || true)"
  if [ -z "$ULTIMO_TAG" ]; then
    echo "Uso: ./release.sh [X.Y] [\"mensaje del tag\"]   (ej: ./release.sh 2.6)"
    echo "     Sin X.Y se usa el ultimo tag +0.1, y ahora mismo no hay ningun tag v*."
    exit 1
  fi
  VER_IN="$(printf '%s' "$ULTIMO_TAG" | awk -F. '{ m = $1; sub(/^v/, "", m); n = $2 + 1; if (n > 99) { m++; n = 0 } printf "%s.%d", m, n }')"
  echo "[i] sin argumento: toca $VER_IN (ultimo tag $ULTIMO_TAG, +0.1)"
fi
VER="${VER_IN#v}"                                   # quita una 'v' inicial si la hay
# DOS numeros, no tres (24-ago-2026, decision del usuario). Con tres se acabo
# gastando un numero por commit: 81 etiquetas en seis semanas y 19 en un solo
# dia. Con dos, una version es una TANDA de trabajo, no un cambio suelto.
# Las etiquetas viejas de tres numeros siguen siendo validas y legibles.
if ! printf '%s' "$VER" | grep -Eq '^[0-9]+\.[0-9]+$'; then
  echo "ERROR: '$VER_IN' no tiene el formato X.Y (ej: 1.12)."
  echo "       Desde el 24-ago-2026 las versiones llevan DOS numeros, no tres."
  exit 1
fi
TAG="v$VER"
MSG="${2:-Joint SPL 145 Control $TAG}"

# ── 0b) hace falta 'gh': sin él no hay Release ──────────────────────────────
# Se comprueba AQUÍ, antes de crear el tag y de compilar, que es cuando abortar
# es gratis. Antes esto se miraba al final y, si faltaba 'gh', el script se
# quedaba en "AVISO" y seguía: el código y el tag subidos y la Release sin
# publicar, o sea una publicación a medias (auditoría del 15-oct-2026).
if ! command -v gh >/dev/null 2>&1; then
  echo "ERROR: no está 'gh' (GitHub CLI) y sin él no se puede publicar la Release."
  echo "       Instálalo (https://cli.github.com), entra con 'gh auth login' y"
  echo "       vuelve a lanzar ./release.sh $VER_IN. Todavía no se ha tocado nada."
  exit 1
fi

# ── ¿estamos en una rama? (un HEAD desprendido no se puede publicar) ────────
# `git push origin "$(git branch --show-current)"` con HEAD desprendido deja el
# refspec vacio y el push muere con un error críptico ("refspec inválido: ''")
# DESPUÉS de haber creado el tag. Se mira aquí, con lo demás (16-oct-2026).
if [ -z "$(git branch --show-current)" ]; then
    echo "ERROR: HEAD está desprendido (detached): no sé a qué rama subir el código."
    echo "       Ponte en la rama de trabajo (git switch main) y vuelve a lanzarlo."
    exit 1
fi

# ── 1) working tree limpio (ignorando el churn conocido de dependencies.lock) ─
# sdkconfig se reescribe solo en cada build, asi que se restaura ANTES de mirar
# si el arbol esta limpio. OJO con hacerlo en UNA sola orden: en cabina5
# dependencies.lock NO esta versionado (esta en .gitignore) y `git checkout a b`
# aborta ENTERO si un pathspec no existe... con el `|| true` eso pasaba
# desapercibido y sdkconfig NO se restauraba, asi que cualquier churn del build
# dejaba el arbol "sucio" y el script se negaba a grabar/publicar (auditoria del
# 16-oct-2026). Dos ordenes separadas: cada una hace lo que puede.
#
# A12-05 (auditoria del 29-nov-2026): `git checkout` descartaba los cambios del
# usuario EN SILENCIO, y tras el build NADIE restauraba el lock reescrito por
# idf.py (con la ruta ABSOLUTA de esta maquina): el arbol quedaba sucio despues
# de cada release y el tag no reproduce su .bin. Ahora se respaldan los dos
# ficheros, se AVISA si habia cambios reales, y se restauran al salir pase lo que
# pase (trap), como hace verificar_todo.sh con el lock.
LOCK_RESPALDO="$(mktemp)"
SDK_RESPALDO="$(mktemp)"
SDK2_RESPALDO="$(mktemp)"
cp dependencies.lock "$LOCK_RESPALDO" 2>/dev/null || true
cp sdkconfig "$SDK_RESPALDO" 2>/dev/null || true
cp sdkconfig.rev3_v2 "$SDK2_RESPALDO" 2>/dev/null || true
restaurar_config() {
    cp "$LOCK_RESPALDO" dependencies.lock 2>/dev/null || true
    cp "$SDK_RESPALDO" sdkconfig 2>/dev/null || true
    cp "$SDK2_RESPALDO" sdkconfig.rev3_v2 2>/dev/null || true
}
restaurar_lock_sdk() {
    restaurar_config
    rm -f "$LOCK_RESPALDO" "$SDK_RESPALDO" "$SDK2_RESPALDO"
}
trap restaurar_lock_sdk EXIT INT TERM
if ! git diff --quiet -- sdkconfig sdkconfig.rev3_v2 dependencies.lock 2>/dev/null; then
    echo "WARN: sdkconfig/sdkconfig.rev3_v2/dependencies.lock tenian cambios SIN"
    echo "      COMMITEAR: este release se compila y publica con lo COMMITEADO"
    echo "      (tus cambios no entran en el .bin) y se restauran al terminar."
fi
git checkout -- sdkconfig 2>/dev/null || true
git checkout -- sdkconfig.rev3_v2 2>/dev/null || true
git checkout -- dependencies.lock 2>/dev/null || true
if [ -n "$(git status --porcelain | grep -v 'dependencies.lock' || true)" ]; then
  echo "ERROR: tienes cambios sin commitear. Haz commit antes de releasear:"
  git status --short
  exit 1
fi

# ── 1b) la bateria rapida ANTES del tag (A12-09, auditoria del 29-nov-2026) ──
# Ningun release corria tests antes de publicar: la regla "comprobarlo todo"
# dependia de acordarse. Se corre la bateria --rapido (sin builds, segundos) y
# se aborta si falla: abortar AQUI es gratis, con el tag ya creado quedaria un
# tag huerfano. La ruta se puede cambiar con VERIFICAR= si joint vive en otro
# sitio.
VERIFICAR="${VERIFICAR:-$HOME/joint/scripts/verificar_todo.sh}"
if [ ! -f "$VERIFICAR" ]; then
  echo "ERROR: no encuentro la bateria de verificacion en $VERIFICAR"
  echo "       (ajusta la variable VERIFICAR si tu arbol de joint esta en otro sitio)"
  exit 1
fi
# OJO con la regla 8 de auditar.sh ("el build no puede ser mas viejo que el
# ultimo commit"): aqui el build/ que hay es el del release ANTERIOR, porque el
# build desde cero de este release viene despues (paso 3, ya con el tag creado).
# Esa regla se salta SOLO en esta pasada, y debajo --justo despues de compilar--
# se vuelve a correr la auditoria ENTERA antes de subir nada (11-dic-2026: sin
# esto, cualquier release con commits nuevos abortaba siempre en este punto).
export AUDITAR_SIN_BUILD_VIEJO=1
if ! bash "$VERIFICAR" --rapido; then
  echo "ERROR: la bateria rapida ha fallado (ver arriba). Sin tests en verde no"
  echo "       hay tag ni Release: arregla lo que falle y vuelve a lanzar release.sh."
  exit 1
fi
unset AUDITAR_SIN_BUILD_VIEJO

# ── 2) crear el tag (aborta si ya existe) ────────────────────────────────────
if git rev-parse "$TAG" >/dev/null 2>&1; then
  echo "ERROR: el tag $TAG ya existe. Usa otro número o bórralo con: git tag -d $TAG"
  exit 1
fi
git tag -a "$TAG" -m "$MSG"
echo "[ok] tag $TAG creado sobre $(git rev-parse --short HEAD)"

# ── 3) build limpio (fuerza recompilar la versión/fecha) ─────────────────────
if [ ! -f "$IDF_EXPORT" ]; then
  echo "ERROR: no encuentro ESP-IDF en $IDF_EXPORT"; exit 1
fi
# Si el Python del sistema no coincide con el del venv de IDF, export.sh no
# encuentra el entorno (el sistema paso a 3.14 y el venv es 3.12). Se elige el
# unico venv idf5.5_py*_env si no viene ya en el entorno.
if [ -z "${IDF_PYTHON_ENV_PATH:-}" ]; then
  for cand in "$HOME/.espressif/python_env/idf5.5_py"*_env; do
    if [ -x "$cand/bin/python" ]; then
      export IDF_PYTHON_ENV_PATH="$cand"
    fi
  done
fi
# shellcheck disable=SC1090
if ! . "$IDF_EXPORT" >/dev/null 2>&1; then
  echo "ERROR: no pude cargar el entorno de ESP-IDF ($IDF_EXPORT)." >&2
  echo "       Si el venv existe, exporta IDF_PYTHON_ENV_PATH y reintenta." >&2
  exit 1
fi

# ── 2b) parches al IDF (idempotente) ────────────────────────────────────────
# La logica vive en scripts/aplicar_parche_idf.sh, compartida con build_p4.sh y
# con el CI: antes estaba solo aqui y por eso el CI compilaba con el IDF sin
# parchear (auditoria del 23-sep-2026). Ver patches/LEEME.md.
"$PWD/scripts/aplicar_parche_idf.sh"

# Anti-gotcha (ESP-IDF cachea la versión/fecha en el configure de CMake y no la
# refresca en builds incrementales -> el About mostraba datos viejos). Doble
# seguro: 'reconfigure' re-ejecuta CMake recapturando `git describe`, y borrar el
# .obj obliga a recompilar esp_app_desc con la fecha/versión de ahora.
# Build DESDE CERO. El incremental no basta: con el arbol de build/ viejo se
# mezclan objetos compilados con otra version de IDF y el binario sale diciendo
# una version que no es la que se esta usando (fue justo lo que paso).
# Unos minutos mas por publicacion, a cambio de que lo que se publica sea lo
# que se cree que es.
rm -rf build "$V2_BUILD"

# ── 2c) parches a COMPONENTES GESTIONADOS (esp_video, idempotente) ──────────
# managed_components/ esta en .gitignore, asi que un arreglo ahi se pierde en
# cualquier arbol limpio (y el CI compilaria otra cosa). El parche de la camara
# para P4 v1.x vive en patches/esp_video/ y este script lo aplica en todos los
# caminos que compilan; si no aplica, ABORTA (mejor no publicar que publicar sin
# camara). Ver patches/LEEME.md.
"$PWD/scripts/aplicar_parche_esp_video.sh"
"$PWD/scripts/aplicar_parche_esp_hosted.sh"

idf.py build

# El build reescribe ficheros VERSIONADOS (sdkconfig y dependencies.lock). El
# sello de la variante se calcula al CONFIGURAR: si no se restauran antes de
# configurar la B, la B se marca JB_BUILD_DIRTY 1 y se publica "sin commitear"
# aunque el codigo sea el del tag. Paso en la v5.98 (rev3v2): el primer build
# dejo sdkconfig tocado y la segunda variante salio con el sello sucio. Se
# restaura (no se borran los respaldos: el trap los volvera a poner al salir)
# entre una variante y la otra, y tambien al terminar la B.
restaurar_config

# Variante B (placa nueva): P4 rev>=3.0 + panel V2, con su propio sdkconfig.
# El sdkconfig de cada variante es mutuamente excluyente; se compilan las dos
# para que el release lleve firmware para las dos revisiones de hardware.
echo "[..] compilando variante P4 rev3.x + panel V2 ($V2_BUILD)"
idf.py -B "$V2_BUILD" -D SDKCONFIG="$V2_SDKCONFIG" build
restaurar_config

# ── 3b) la version de ESP-IDF que lleva DENTRO el binario == la que se usa ─────
IDF_VER="$(idf.py --version 2>/dev/null | grep -oE 'v[0-9]+\.[0-9]+\.[0-9]+' | head -1)"
EN_BIN="$(strings "$APP_BIN" | grep -oE 'v[0-9]+\.[0-9]+\.[0-9]+' | sort -u | tr '\n' ' ')"
echo "[info] ESP-IDF en uso: $IDF_VER · versiones dentro del .bin: $EN_BIN"
case "$EN_BIN" in
  *"$IDF_VER"*) echo "[ok] el binario lleva el IDF con el que se ha compilado" ;;
  *) echo "ERROR: el .bin NO lleva $IDF_VER (lleva: $EN_BIN)."
     echo "       Casi seguro es un arbol de build mezclado: borra build/ y repite."
     exit 1 ;;
esac
EN_BIN_V2="$(strings "$APP_BIN_V2" | grep -oE 'v[0-9]+\.[0-9]+\.[0-9]+' | sort -u | tr '\n' ' ')"
echo "[info] variante rev3v2 · versiones dentro del .bin: $EN_BIN_V2"
case "$EN_BIN_V2" in
  *"$IDF_VER"*) echo "[ok] el binario de la variante lleva el IDF con el que se ha compilado" ;;
  *) echo "ERROR: el .bin de la variante NO lleva $IDF_VER (lleva: $EN_BIN_V2)."
     echo "       Casi seguro es un arbol de build mezclado: borra $V2_BUILD/ y repite."
     exit 1 ;;
esac

# ── 4) imagen fusionada para el release ──────────────────────────────────────
# Limpiar ANTES de generar la nueva: el patron de un release anterior en
# build/ coincide con el nombre que se esta a punto de crear (mismo prefijo
# "-esp32p4-full.bin"), asi que borrar despues se cargaba la recien creada.
rm -f build/joint-spl-145-control-v*-esp32p4-full.bin

OUT="joint-spl-145-control-$TAG-esp32p4-full.bin"
( cd build && python -m esptool --chip esp32p4 merge_bin -o "$OUT" @flash_args )

# La copia a RELDIR se hace AL FINAL (paso 6c), despues de que el push y la
# Release hayan salido bien: esta carpeta es "lo que se lleva a la autocaravana" y
# tiene que contener lo ultimo PUBLICADO. Antes se copiaba y se borraba la version
# anterior aqui mismo, antes del push: si el push fallaba (el SSH a GitHub se
# bloquea a ratos, visto el 23-sep-2026) quedaba un binario que nadie podia
# descargar y el bueno ya estaba borrado. Auditoria del 23-sep-2026.
APP_CON_TAG="build/joint-spl-145-control-$TAG-app.bin"
cp "$APP_BIN" "$APP_CON_TAG"
# Variante rev3v2: misma app con su sdkconfig, imagen completa y app-bin.
OUT_V2="joint-spl-145-control-$TAG-rev3v2-esp32p4-full.bin"
( cd "$V2_BUILD" && python -m esptool --chip esp32p4 merge_bin -o "../build/$OUT_V2" @flash_args )
APP_CON_TAG_V2="build/joint-spl-145-control-$TAG-rev3v2-app.bin"
cp "$APP_BIN_V2" "$APP_CON_TAG_V2"
echo "[ok] binarios listos en build/: $OUT y $(basename "$APP_CON_TAG")"
echo "[ok] variante rev3v2 en build/: $OUT_V2 y $(basename "$APP_CON_TAG_V2")"
ASSETS_ESPERADOS=("$(basename "$APP_CON_TAG")" "$OUT" "$(basename "$APP_CON_TAG_V2")" "$OUT_V2")

# ── 5) verificar que la versión embebida == tag ──────────────────────────────
EMB="$(python3 - "$APP_BIN" <<'PY'
import sys
with open(sys.argv[1],'rb') as f: d=f.read(0x120)
print(d[0x20+16:0x20+48].split(b'\x00')[0].decode('ascii','replace'))
PY
)"
echo "[info] versión embebida en el binario: '$EMB'   (tag: '$TAG')"
if [ "$EMB" != "$TAG" ]; then
  # Cortar AQUI: todavia no se ha subido ni publicado nada, asi que abortar es
  # gratis. Antes solo avisaba y seguia, y eso dejaba una Release publicada con
  # un .bin que dice otra version: justo el fichero que se lleva a la
  # autocaravana por OTA (auditoria del 13-sep-2026).
  echo "ERROR: la version embebida ('$EMB') no es la del tag ('$TAG'): NO publico nada." >&2
  echo "       Revisa 'git describe --tags' y si hay commits por encima del tag." >&2
  echo "       El tag $TAG se ha creado; borralo con:  git tag -d $TAG" >&2
  exit 1
fi
EMB_V2="$(python3 - "$APP_BIN_V2" <<'PY'
import sys
with open(sys.argv[1],'rb') as f: d=f.read(0x120)
print(d[0x20+16:0x20+48].split(b'\x00')[0].decode('ascii','replace'))
PY
)"
echo "[info] versión embebida en el binario rev3v2: '$EMB_V2'   (tag: '$TAG')"
if [ "$EMB_V2" != "$TAG" ]; then
  echo "ERROR: la version embebida en la variante ('$EMB_V2') no es la del tag ('$TAG'): NO publico nada." >&2
  echo "       El tag $TAG se ha creado; borralo con:  git tag -d $TAG" >&2
  exit 1
fi

# ── 5b) y el SELLO tiene que ser el del tag (22-nov-2026) ────────────────────
# El sello (build/version_build.h, lo que el About y el log pintan al lado de la
# version) se genera al CONFIGURAR. Aqui se configuro despues de crear el tag, y
# el build es desde cero, asi que tiene que decir el tag. Si dijera otra cosa, se
# publicaria un .bin cuyo rotulo miente. Se corta ANTES de subir nada.
for SELLO in build/version_build.h "$V2_BUILD/version_build.h"; do
  if ! grep -qxF -- "#define JB_VERSION_TAG  \"$TAG\"" "$SELLO" 2>/dev/null; then
    echo "ERROR: el sello ($SELLO) no es del tag $TAG:" >&2
    grep 'JB_VERSION_TAG' "$SELLO" 2>/dev/null || echo "       (no existe $SELLO)" >&2
    echo "       No se publica un .bin cuyo rotulo dice otra cosa. El tag $TAG" >&2
    echo "       se ha creado; borralo con:  git tag -d $TAG" >&2
    exit 1
  fi
  if ! grep -qxF -- "#define JB_BUILD_DIRTY  0" "$SELLO" 2>/dev/null; then
    echo "ERROR: el sello ($SELLO) se genero con el arbol SUCIO (JB_BUILD_DIRTY != 0)." >&2
    echo "       Se publicaria un .bin con 'sin commitear' aunque el codigo sea el del tag." >&2
    echo "       Restaura sdkconfig/dependencies.lock antes de configurar cada variante;" >&2
    echo "       el tag $TAG se ha creado y se puede borrar con: git tag -d $TAG" >&2
    exit 1
  fi
done
echo "[ok] el sello de las dos variantes es el del tag ($TAG) y el arbol estaba limpio"
# La variante rev3v2 tiene que llevar de verdad las opciones que la hacen
# arrancar en la placa nueva (no vale que el sdkconfig exista y no se aplique).
for PAR in "#define CONFIG_JOINT_PANEL_LCD_V2 1" \
           "#define CONFIG_ESP32P4_REV_MIN_FULL 301" \
           "#define CONFIG_ESP_HOSTED_HOST_SDIO_CLK_KHZ 10000"; do
  grep -qxF -- "$PAR" "$V2_BUILD/config/sdkconfig.h" 2>/dev/null || {
    echo "ERROR: la variante rev3v2 no lleva '$PAR' en su sdkconfig.h: NO publico nada." >&2
    echo "       El tag $TAG se ha creado; borralo con:  git tag -d $TAG" >&2
    exit 1
  }
done
echo "[ok] la variante rev3v2 lleva panel V2, P4 rev3.x y SDIO a 10 MHz"

# ── 5c) la auditoria ENTERA, ahora contra el build recien hecho (11-dic-2026) ─
# En el paso 1b se salto la regla del build viejo a proposito; aqui ya hay build
# desde cero de este tag, asi que se corre la auditoria completa: es la unica
# pasada que mira el binario que se va a publicar. Si falla, el tag se borra y
# no se sube nada.
if ! bash test/auditar.sh; then
  echo "ERROR: la auditoria ha fallado contra el build recien compilado: NO publico nada." >&2
  echo "       El tag $TAG se borra para que se pueda reintentar:  (git tag -d $TAG)" >&2
  git tag -d "$TAG" >/dev/null
  exit 1
fi
echo "[ok] auditoria contra el build de $TAG"

# ── 6) PUBLICAR: subir código, tag y Release ────────────────────────────────
#
# Esto lo hacía el humano copiando y pegando los comandos que el script
# imprimía... y por eso la última Release publicada era la v1.5.5 con 74 tags
# creados: el repo enseñaba como "Latest" una versión de hacía tres semanas
# mientras el aparato llevaba otra (visto el 24-ago-2026). Un paso que depende
# de que alguien se acuerde no es un paso del proceso, es una intención.
#
# Las notas salen del MENSAJE DEL TAG, que ya se escribe al crearlo. Si hay un
# NOTAS.md al lado, manda ese.
RAMA="$(git branch --show-current)"
echo "[..] subiendo código y tag"
git push origin "$RAMA" "$TAG"

if ! command -v gh >/dev/null 2>&1; then
  # No debería llegar aquí (se comprueba en el paso 0b, antes de crear el tag),
  # pero si pasa NO se sigue: el código y el tag YA están subidos, así que
  # dejarlo así es una publicación a medias, que es lo que este script evita.
  echo "ERROR: 'gh' ha desaparecido a mitad de la publicación (¿el PATH?)."
  echo "       El código y el tag $TAG YA están subidos; falta la Release. Instala"
  echo "       'gh', entra con 'gh auth login' y publícala con:"
  echo "       gh release create $TAG -R $REPO --title \"Joint SPL 145 Control $TAG\" \\"
  echo "          --notes-from-tag \"build/$OUT\" \"$APP_CON_TAG\" \"build/$OUT_V2\" \"$APP_CON_TAG_V2\""
  exit 1
elif gh release view "$TAG" -R "$REPO" >/dev/null 2>&1; then
  # La Release YA existía: antes esto decía "[ok] no la toco" y seguía, así que
  # una Release a la que le faltara el .bin (creada a mano, o con el asset
  # borrado) acababa en "PUBLICADO" -- y luego scripts/grabar.sh se negaba a
  # grabar sin decir por qué. Ahora se comprueban SUS DOS assets (el app-bin de
  # OTA y la imagen completa) y se sube el que falte (auditoría del 16-oct-2026).
  echo "[ok] la Release $TAG ya existe, compruebo sus assets"
  ASSETS="$(gh release view "$TAG" -R "$REPO" --json assets --jq '.assets[].name' 2>/dev/null || true)"
  for a in "${ASSETS_ESPERADOS[@]}"; do
    if printf '%s\n' "$ASSETS" | grep -qxF "$a"; then
      echo "[ok] la Release $TAG ya tiene $a"
      continue
    fi
    echo "[..] le falta $a (tiene: ${ASSETS:-nada}); lo subo"
    SUBIR_A="build/$a"
    [ -f "$SUBIR_A" ] || { echo "ERROR: no encuentro $SUBIR_A para subirlo"; exit 1; }
    gh release upload "$TAG" -R "$REPO" "$SUBIR_A" || true
    ASSETS="$(gh release view "$TAG" -R "$REPO" --json assets --jq '.assets[].name' 2>/dev/null || true)"
    if ! printf '%s\n' "$ASSETS" | grep -qxF "$a"; then
      echo
      echo "ERROR: la Release $TAG sigue sin '$a' (visto: ${ASSETS:-nada}). Súbelo a mano:"
      echo "  gh release upload $TAG -R $REPO \"$SUBIR_A\""
      exit 1
    fi
    echo "[ok] subido $a"
  done
else
  # Las notas SALEN DEL HISTORIAL, no de un fichero a mano.
  #
  # Aqui habia un "si existe NOTAS.md, usalo". NOTAS.md se escribio para la
  # v1.5.5 y nadie volvio a tocarlo, asi que las CUARENTA releases siguientes se
  # publicaron con el texto de la v1.5.5 (visto el 24-ago-2026). Un fichero que
  # hay que acordarse de actualizar acaba mintiendo; el log no.
  #
  # NOTAS.md sigue valiendo como texto a medida, pero SOLO si su primera linea
  # nombra esta version. Si habla de otra, se ignora y se avisa.
  NOTAS_TMP="/tmp/notas-$TAG.md"
  if [ -f NOTAS.md ] && head -1 NOTAS.md | grep -qF "$TAG"; then
    NOTAS=(--notes-file NOTAS.md)
  else
    if [ -f NOTAS.md ]; then
      echo "[i] NOTAS.md habla de otra version, lo ignoro y uso el historial"
    fi
    # "v*.*" vale para los dos formatos: el comodin abarca tambien el punto,
    # asi que encuentra igual v1.12 que las viejas v1.11.18.
    ANTERIOR=$(git describe --tags --abbrev=0 --match "v*.*" "$TAG^" 2>/dev/null || true)
    {
      if [ -n "$ANTERIOR" ]; then
        echo "Cambios desde $ANTERIOR:"
        echo
        git log --no-merges --format='- %s' "$ANTERIOR..$TAG"
      else
        echo "Primera version publicada."
      fi
      echo
      echo "---"
      echo "Hay dos variantes de hardware, con binarios separados:"
      echo "- Placa antigua (P4 rev<3.0 + panel original): app y full sin sufijo."
      echo "- Placa nueva (P4 rev3.2 + panel V2): app y full con sufijo -rev3v2."
      echo "Firmware completo: SOLO para una placa virgen (borra los ajustes guardados)."
      echo "Para una placa usada: \`scripts/grabar.sh <puerto> [--antigua|--rev3v2]\` (graba el asset publicado) o el app-bin por Wi-Fi en /ota."
    } > "$NOTAS_TMP"
    NOTAS=(--notes-file "$NOTAS_TMP")
  fi
  echo "[..] publicando la Release en GitHub"
  if gh release create "$TAG" -R "$REPO" \
       --title "Joint SPL 145 Control $TAG" \
       "${NOTAS[@]}" \
       "build/$OUT" "$APP_CON_TAG" "build/$OUT_V2" "$APP_CON_TAG_V2"; then
    echo "[ok] Release $TAG publicada con el firmware completo y el app-bin de OTA"
  else
    echo "AVISO: GitHub no ha creado la Release (¿un 5xx suyo? paso el 16-oct-2026)."
  fi
fi
# SE COMPRUEBA, no se da por hecho: sin Release, el tag esta subido y el .bin
# donde siempre, pero nadie puede descargarlo -- y scripts/grabar.sh no dejaria
# grabar la placa. Se dice aqui, con el comando para reintentarlo.
if ! gh release view "$TAG" -R "$REPO" >/dev/null 2>&1; then
  echo
  echo "LA RELEASE $TAG NO ESTA PUBLICADA (el tag si). Reintenta con:"
  echo "  gh release create $TAG -R $REPO --title \"Joint SPL 145 Control $TAG\" \\"
  echo "     --notes-from-tag \"build/$OUT\" \"$APP_CON_TAG\" \"build/$OUT_V2\" \"$APP_CON_TAG_V2\""
  exit 1
fi

# Y ADEMÁS tiene que llevar SUS DOS .bin, con los nombres exactos (A12-14,
# auditoria del 29-nov-2026): antes valia con que hubiera ALGUN .bin, y una
# Release con el asset de OTRA version (o con un .bin de otro proyecto subido a
# mano) pasaba. cabina5 ya lo comprueba asi; aqui faltaba. GitHub tarda un
# momento en procesar lo que acaba de subir `gh release create`, asi que se
# hacen 5 comprobaciones con 2 s de espera (unos 10 s en total) antes de darla
# por incompleta. En este punto el .bin sigue en build/ (a ~/joint-releases se
# copia en el paso 6c, solo cuando la Release está bien).
ASSETS=""
FALTAN=""
for _ in 1 2 3 4 5; do
  ASSETS="$(gh release view "$TAG" -R "$REPO" --json assets --jq '.assets[].name' 2>/dev/null || true)"
  FALTAN=""
  for a in "${ASSETS_ESPERADOS[@]}"; do
    printf '%s\n' "$ASSETS" | grep -qxF "$a" || FALTAN="${FALTAN:+$FALTAN }$a"
  done
  if [ -z "$FALTAN" ]; then break; fi
  sleep 2
done
if [ -n "$FALTAN" ]; then
  echo
  echo "ERROR: el tag $TAG quedó subido, pero la Release está INCOMPLETA: le"
  echo "       falta(n)$FALTAN (visto: ${ASSETS:-ninguno}). El firmware sigue en"
  echo "       build/; súbelo a mano y vuelve a mirar:"
  echo "  gh release upload $TAG -R $REPO \"build/$OUT\" \"$APP_CON_TAG\" \"build/$OUT_V2\" \"$APP_CON_TAG_V2\""
  exit 1
fi
echo "[ok] la Release $TAG lleva sus cuatro .bin (antigua y rev3v2)"

# ── 6c) ahora si: dejar en ~/joint-releases SOLO lo publicado ───────────────
# Se llega aqui con el push y la Release ya hechos (o con la Release ya
# existente), asi que lo que se copia es descargable. Se borra la version
# anterior de esa carpeta justo despues de copiar la nueva.
mkdir -p "$RELDIR"
rm -f "$RELDIR"/joint-spl-145-control-v*-esp32p4-full.bin \
      "$RELDIR"/joint-spl-145-control-v*-app.bin
mv "build/$OUT" "$RELDIR/"
mv "$APP_CON_TAG" "$RELDIR/joint-spl-145-control-$TAG-app.bin"
mv "build/$OUT_V2" "$RELDIR/"
mv "$APP_CON_TAG_V2" "$RELDIR/joint-spl-145-control-$TAG-rev3v2-app.bin"
echo "[ok] $RELDIR actualizado (antigua y rev3v2, full + app), version anterior borrada"
echo "[ok] sha256 del app-bin antiguo: $(sha256sum "$RELDIR/joint-spl-145-control-$TAG-app.bin" | awk '{print $1}')"
echo "[ok] sha256 del app-bin rev3v2:  $(sha256sum "$RELDIR/joint-spl-145-control-$TAG-rev3v2-app.bin" | awk '{print $1}')"

# ── 7) lo que queda por hacer a mano ────────────────────────────────────────
cat <<EOF

────────────────────────────────────────────────────────────────────────────
PUBLICADO: código, tag y Release de $TAG. Solo queda grabar:

  scripts/grabar.sh /dev/ttyACM0

  # (eso comprueba que la version esta publicada, que el asset de la Release es
  #  el de ESTA version -- nombre y sha256 -- y que en el puerto hay una P4, no
  #  una cabina. A mano, sin comprobaciones, sigue estando \`idf.py -p PUERTO
  #  flash\`, pero es el camino por el que se grabo la v4.38 con la Release en la
  #  v4.37: mejor el script.)

  # Placa ANTIGUA (P4 rev<3.0 + panel original):
  #   app OTA: $RELDIR/joint-spl-145-control-$TAG-app.bin
  # Placa NUEVA (P4 rev3.2 + panel V2):
  #   app OTA: $RELDIR/joint-spl-145-control-$TAG-rev3v2-app.bin

────────────────────────────────────────────────────────────────────────────

En $RELDIR quedan las dos variantes (app-bin + full de cada una). No son
intercambiables: el binario de una revision no arranca en la otra.

⚠️  EL .bin "full" ES PARA UNA PLACA VIRGEN, NO PARA ACTUALIZAR.
    merge_bin rellena con 0xFF los huecos entre particiones, y en uno de esos
    huecos esta la NVS: grabarlo desde el principio BORRA TODOS LOS AJUSTES
    guardados (umbrales del frigo, red Wi-Fi, claves Victron, calibraciones...)
    y todo vuelve a los valores de fabrica del programa.
    Para actualizar: "scripts/grabar.sh PUERTO" o el app-bin por OTA.
EOF
