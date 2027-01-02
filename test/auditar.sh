#!/usr/bin/env bash
# auditar.sh — Comprobaciones que evitan que vuelvan fallos YA cazados.
#
# Cada regla de aqui existe por algo que paso de verdad (auditoria 21-sep-2026):
#   - la camara salio VERDE porque una opcion estaba en sdkconfig.defaults pero
#     nunca llego al sdkconfig compilado  -> se comprueba EN EL BINARIO
#   - la conexion era ERRATICA por el pool de sockets  -> se comprueba el valor
#   - dos tareas se quedaban sin pila  -> se comprueba el tamano declarado
#   - habia 31 strcpy  -> se vigila que no aparezcan nuevos con origen no literal
set -uo pipefail
cd "$(dirname "$0")/.." || exit 1
fallos=0
ok()    { printf '  ok    %s\n' "$1"; }
mal()   { printf '  FALLO %s\n' "$1"; fallos=$((fallos+1)); }

# NO USAR `productor | grep -q patron` EN ESTE FICHERO (12-dic-2026): con
# `set -o pipefail`, grep -q cierra el tubo en cuanto acierta, el productor
# muere con SIGPIPE y la tuberia sale 141 aunque la regla haya pasado. La
# seccion 30 salio en ROJO en la bateria del 12-dic (y en verde un minuto
# despues) por esto. `hay` cuenta con grep -c, que lee todo el tubo.
hay() { local n; n=$(grep -c -- "$1" 2>/dev/null || true); [ "${n:-0}" -gt 0 ]; }

# ── EN CI, NO TENER BUILD ES UN FALLO (16-oct-2026) ─────────────────────────
# Las reglas que miran el BINARIO o el sdkconfig.h se saltaban en silencio si no
# existia build/ ("se omite"), asi que el dia que el step del build falle, se
# renombre o se cambie el orden, esta auditoria diria OK sin haber mirado nada.
# En CI el build va ANTES: si falta, es un fallo del workflow y se dice.
if [ -n "${CI:-}" ] && [ ! -f build/config/sdkconfig.h ]; then
    mal "no hay build/config/sdkconfig.h y en CI se compila antes de auditar: revisa el workflow (o el step del build)"
fi

echo "=== 1. Opciones criticas EN EL BINARIO compilado ==="
H=build/config/sdkconfig.h
if [ -f "$H" ]; then
    grep -q "^#define CONFIG_ESP_VIDEO_ENABLE_ISP_PIPELINE_CONTROLLER 1" "$H" \
        && ok "la IPA (ISP pipeline) esta encendida" || mal "la IPA (ISP pipeline) NO esta encendida (camara verde)"
    grep -q "^#define CONFIG_CAMERA_OV02C10 1" "$H" \
        && ok "el driver del OV02C10 esta dentro" || mal "el driver del OV02C10 NO esta"
    v=$(grep -E "^#define CONFIG_LWIP_MAX_SOCKETS " "$H" | awk '{print $3}')
    [ "${v:-0}" -ge 20 ] && ok "pool de sockets = $v (>=20)" || mal "pool de sockets = ${v:-?} (<20: conexion erratica)"
    v=$(grep -E "^#define CONFIG_LWIP_MAX_ACTIVE_TCP " "$H" | awk '{print $3}')
    [ "${v:-0}" -ge 20 ] && ok "conexiones TCP activas = $v (>=20)" || mal "TCP activas = ${v:-?} (<20: muerde antes que el pool)"
else
    echo "  (sin build: se omite; compila antes con scripts/build_p4.sh)"
fi

echo "=== 2. Pilas de tarea (ninguna por debajo de 4096) ==="
# solo NUESTRO codigo: los componentes de Espressif (espressif__*) traen sus
# propias pilas y no es cosa nuestra, y ademas algun ejemplo suyo no se compila.
# OJO con -h: sin la ruta no se pueden excluir los componentes de Espressif, y su
# ejemplo de esp_hosted trae una tarea de 1024 que no es nuestra (fallo detectado
# el 21-sep-2026 al ver que el verificador se quejaba de codigo ajeno).
# OJO con el parseo: la version anterior imprimia el NOMBRE de la tarea y lo
# comparaba con 3072, y en awk una cadena vale 0 -> "0 < 3072" -> nunca cazaba
# nada (fallo silencioso detectado el 3-oct-2026 metiendo una tarea de 1024 a
# proposito). Ahora se extrae el numero con sed y se compara el numero.
pila_baja=$(grep -rE 'xTaskCreate\([a-zA-Z_0-9]+, *"[a-z_0-9]+", *[0-9]{3,5}' main components --include="*.c" 2>/dev/null \
    | grep -v managed_components | grep -v espressif__ \
    | sed -E 's/^([^:]+):.*"([a-z_0-9]+)", *([0-9]+).*/\3 \2 \1/' \
    | awk '$1+0 < 3072 {print "        " $2 " (" $1 ") en " $3}' | head -5)
[ -z "$pila_baja" ] && ok "ninguna tarea nuestra con pila < 3072" || { mal "tareas con pila < 3072:"; echo "$pila_baja" | sed 's/^/        /'; }

echo "=== 2b. LVGL siempre bajo cerrojo ==="
# Medido a golpes el 2-oct-2026: llamar a LVGL sin el lock acaba en panic
# (get_prop_core, lv_obj_style.c). Se vigilan los dos casos que de verdad
# pueden pasar:
#   (A) un fichero que CREA una tarea y ademas toca LVGL
#   (B) un fichero FUERA de main/ui/ que toca LVGL (handlers del httpd, capturas,
#       splash, red...): el codigo de main/ui/ es la capa de UI y se ejecuta en la
#       tarea de LVGL, asi que ahi el lock no hace falta (y pedirlo seria ruido).
# Excepciones revisadas a mano, cada una con su porque:
#   main/alarma_estado.c: crea alarma_task (el pitido) y esa tarea NO toca LVGL
#     (0 llamadas). Sus lv_ estan en aviso_crear() y en tick_cb(), callback de
#     lv_timer que corre DENTRO de la tarea de LVGL.
#   main/splash.c: sus 35 llamadas se hacen desde splash_show()/splash_hide(), y
#     los DOS sitios que las llaman (main.c) estan dentro de lvgl_port_lock(0).
#     Comprobado leyendo los dos sitios, no el comentario.
#   main/ui.c: es el codigo de la propia tarea de LVGL.
#   main/ui/settings/settings_about.c: su unica tarea nueva (reboot_tarea) no
#     toca LVGL (solo flush de SD/NVS y esp_restart); los lv_* estan en
#     callbacks y timers de LVGL.
EXCEPCIONES_LVGL=" main/alarma_estado.c main/splash.c main/ui.c main/lv_port.c main/esp_bsp.c main/ui/settings/settings_about.c "
sospechosos=""
for f in $(grep -rlE '\blv_[a-z_]+\(' main components --include="*.c" 2>/dev/null | grep -v managed_components | grep -v espressif__); do
    case "$EXCEPCIONES_LVGL" in *" $f "*) continue;; esac
    nlv=$(grep -vE '^[[:space:]]*(/\*|\*|//)' "$f" | grep -cE '\blv_[a-z_]+\(' || true)
    [ "$nlv" -eq 0 ] && continue
    nlock=$(grep -cE 'bsp_display_lock|lvgl_port_lock' "$f" || true)
    [ "$nlock" -gt 0 ] && continue
    ntask=$(grep -cE 'xTaskCreate\(' "$f" || true)
    case "$f" in
        main/ui/*) [ "$ntask" -gt 0 ] && sospechosos="$sospechosos $f" ;;   # (A)
        *)         sospechosos="$sospechosos $f" ;;                          # (B)
    esac
done
[ -z "$sospechosos" ] && ok "LVGL siempre bajo cerrojo (o en la lista revisada)" \
    || mal "tocan LVGL sin bsp_display_lock:$sospechosos"

echo "=== 2d. La OTA: que un firmware malo no deje la placa inservible ==="
# La OTA es el flujo mas peligroso que hay (se actualiza el van desde el portal).
# Cada regla protege un paso concreto de la red de seguridad.
H2="build/config/sdkconfig.h"
if [ -f "$H2" ]; then
    grep -q "^#define CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE 1" "$H2" \
        && ok "rollback del bootloader encendido (una OTA que no arranca se revierte)" \
        || mal "rollback APAGADO: una OTA que no arranque deja la placa sin volver atras"
fi
grep -q "esp_ota_mark_app_valid_cancel_rollback" main/main.c \
    && ok "la app marca el arranque como valido (si no, el rollback se dispara solo)" \
    || mal "la app NO marca el arranque valido: con rollback encendido se reiniciaria en bucle"
OTA=main/portal/ota_update.c
if [ -f "$OTA" ]; then
    grep -qE 'content_len > destino->size' "$OTA" \
        && ok "el OTA rechaza imagenes mayores que la particion (el -full de 9 MB no entra)" \
        || mal "el OTA no comprueba el tamano contra la particion"
    grep -q "esp_ota_end(" "$OTA" && ok "valida la imagen antes de aceptarla (esp_ota_end)" \
        || mal "el OTA no llama a esp_ota_end: aceptaria una imagen corrupta"
    grep -q "esp_ota_set_boot_partition" "$OTA" && ok "fija la particion de arranque" \
        || mal "el OTA no fija la particion de arranque"
    grep -q "esp_ota_abort" "$OTA" && ok "aborta limpio si se corta la subida" \
        || mal "el OTA no aborta si se corta la subida"
fi
grep -q "REQUIRE_AUTH_STRICT(req)" main/portal/config_server.c \
    && ok "el POST de /ota pide clave (estricta)" \
    || mal "el POST de /ota NO pide clave: cualquiera en el AP podria flashear la placa"
# Sin dos huecos de app y su otadata no hay OTA posible (y un partitions.csv mal
# tocado deja la placa sin poder actualizarse).
grep -qE "^ota_0," partitions.csv && grep -qE "^ota_1," partitions.csv \
    && ok "las dos particiones de app (ota_0/ota_1) existen" \
    || mal "falta ota_0 u ota_1 en partitions.csv: sin los dos huecos no hay OTA"
grep -qE "^otadata," partitions.csv && ok "particion otadata presente" \
    || mal "sin otadata el bootloader no sabe que hueco arrancar"

echo "=== 2e. El watchdog vigila las tareas del enlace con la cabina ==="
# Anadidas el 3-oct-2026, y cada una por un motivo distinto:
#   - udp_latido: si se cuelga, la P4 cree que la cabina se ha muerto (deja de
#     llegar su latido) y empieza a reiniciar su propio AP en cascada.
#   - udp_tx: si se cuelga, la cabina deja de recibir telemetria en silencio.
# Ademas el log del reset tiene que decir el NOMBRE de la tarea, no su numero:
# en el campo "Tarea 7 sin latido" no sirve de nada.
grep -q "WD_TASK_UDP_TX" main/watchdog.h && grep -q "WD_TASK_UDP_LATIDO" main/watchdog.h \
    && ok "las dos tareas del enlace estan en la tabla del watchdog" \
    || mal "falta alguna tarea del enlace en el watchdog (ver watchdog.h)"
grep -q "watchdog_heartbeat(WD_TASK_UDP_TX)" main/net/udp_tx.c \
    && ok "udp_tx late" || mal "udp_tx NO late: su cuelgue no lo veria nadie"
grep -q "watchdog_heartbeat(WD_TASK_UDP_LATIDO)" main/net/udp_latido.c \
    && ok "udp_latido late" || mal "udp_latido NO late: su cuelgue pareceria un problema de radio"
grep -q "WD_TASK_NAMES" main/watchdog.c \
    && ok "el reset controlado dice el nombre de la tarea" \
    || mal "el reset dice el numero de tarea en vez del nombre"
# El monitor ignora a proposito las entradas con s_last_beat == 0 (nunca latio).
# Sin el aviso, una tarea que no llega a arrancar no se vigila NI se dice: hueco
# silencioso cerrado el 3-oct-2026. El plazo tiene que ser 2x el de ESA entrada
# (con un plazo global saltaba con tareas sanas que aun no habian latido: visto).
grep -q "NO ha latido nunca" main/watchdog.c && grep -q "2 \* WD_TASK_TIMEOUT_US_TABLE" main/watchdog.c \
    && ok "avisa de las entradas que nunca han latido (2x su propio plazo)" \
    || mal "falta el aviso de las entradas que nunca laten (hueco silencioso del watchdog)"

echo "=== 2f. OTA de las pantallas (5\" y 3,5\"): validar antes de publicar ==="
# La subida de MAIN/portal/ota_pantalla.c escribe un firmware que otra pantalla
# va a instalar: si se publica un .bin que no es de ese modelo (o a medias), la
# cabina se queda sin arrancar. Cada regla protege un paso de esa cadena.
OTAP=main/portal/ota_pantalla.c
if [ -f "$OTAP" ]; then
    grep -q "0xABCD5432u" "$OTAP" \
        && ok "comprueba el magic de esp_app_desc_t (0xABCD5432)" \
        || mal "la subida no comprueba el magic de esp_app_desc_t"
    grep -qE '^#define PANTALLA_MAX_BYTES[[:space:]]+0x3F0000u' "$OTAP" \
        && ok "el tope de la subida es 0x3F0000 (el del contrato)" \
        || mal "PANTALLA_MAX_BYTES ya no es 0x3F0000"
    grep -q "pantalla_fw_valido(" "$OTAP" \
        && ok "valida proyecto/version con la funcion probada en host" \
        || mal "no usa pantalla_fw_valido(): lo probado en host no seria lo que corre"
    grep -q 'httpd_req_get_hdr_value_str(req, "Content-Length"' "$OTAP" \
        && ok "exige Content-Length antes de recibir (411 sin el)" \
        || mal "la subida no exige Content-Length"
    grep -q "mbedtls_sha256_" "$OTAP" \
        && ok "el sha256 de /api/pantalla/info es real (mbedtls_sha256)" \
        || mal "no calcula el sha256 con mbedtls"
    grep -q '\.tmp' "$OTAP" && grep -q 'rename(' "$OTAP" \
        && ok "escribe a .tmp y publica con rename (nunca un .bin a medias)" \
        || mal "no usa el patron .tmp + rename al publicar el firmware"
    # El reparto importa: la info en el 80 (ligero) y los megabytes en el 8081.
    grep -q "registrar(server, &uri_pantalla_info)" main/portal/config_server.c \
        && ok "/api/pantalla/info va en el servidor ligero (80)" \
        || mal "/api/pantalla/info no esta registrada en el servidor ligero"
    grep -q "registrar(server_heavy, &uri_pantalla_bin)" main/portal/config_server.c \
        && ok "/api/pantalla/bin va en el servidor pesado (8081)" \
        || mal "/api/pantalla/bin no esta registrada en el servidor pesado"
    grep -q "registrar(server_heavy, &uri_pantalla_subir)" main/portal/config_server.c \
        && ok "/api/pantalla/subir va en el servidor pesado (8081)" \
        || mal "/api/pantalla/subir no esta registrada en el servidor pesado"
    # La pagina que usa el movil: en el pesado (mueve los mismos megabytes) y
    # reutilizando pantalla_leer_info(), para que la version que se ve no salga
    # de una segunda lectura que pueda quedarse desfasada.
    grep -q "registrar(server_heavy, &uri_pantalla_pagina)" main/portal/config_server.c \
        && ok "/pantallas va en el servidor pesado (8081)" \
        || mal "/pantallas no esta registrada en el servidor pesado"
    if awk -v fn="ota_pantalla_pagina" '
        index($0, "esp_err_t " fn "(httpd_req_t") > 0 { dentro = 1 }
        dentro {
            if (index($0, "pantalla_leer_info(") > 0) usa = 1
            n = gsub(/\{/, "{"); m = gsub(/\}/, "}")
            llaves += n - m
            if (llaves <= 0 && index($0, "}") > 0) dentro = 0
        }
        END { exit usa ? 0 : 1 }
    ' "$OTAP"; then
        ok "/pantallas lee la version con pantalla_leer_info() (la misma que /info)"
    else
        mal "/pantallas no usa pantalla_leer_info(): la version podria no ser la del /info"
    fi
    # El fichero va EN CRUDO (sin multipart): el servidor escribe el cuerpo tal
    # cual y el .bin llegaria envuelto en separadores MIME si fuera un formulario.
    grep -Fq "x.setRequestHeader('Content-Type','application/octet-stream')" "$OTAP" \
        && grep -Fq "x.send(f.files[0])" "$OTAP" \
        && ok "la pagina manda el .bin en crudo (sin multipart)" \
        || mal "la pagina no manda el .bin en crudo: el servidor recibiria un formulario"
    # El nivel de la subida tiene que ser el de ADMINISTRACION, como el /ota de
    # la propia P4: la clave del portal la llevan la app y las dos cabinas, asi
    # que por debajo de admin cualquiera de ellas podria publicar un firmware
    # para las pantallas. El movil la teclea UNA vez (mismo realm que /ota) y el
    # navegador la reutiliza; y si no hay clave de admin puesta, el nivel
    # estricto cae al del portal y no pide nada.
    if awk -v fn="ota_pantalla_subir" '
        index($0, "esp_err_t " fn "(httpd_req_t") > 0 { dentro = 1 }
        dentro {
            if (index($0, "check_basic_auth_strict_aviso") > 0) estricta = 1
            if (index($0, "REQUIRE_AUTH(req)") > 0) abierta = 1
            n = gsub(/\{/, "{"); m = gsub(/\}/, "}")
            llaves += n - m
            if (llaves <= 0 && index($0, "}") > 0) dentro = 0
        }
        END { exit (estricta && !abierta) ? 0 : 1 }
    ' "$OTAP"; then
        ok "la subida de pantallas pide la clave de administracion (como /ota)"
    else
        mal "la subida de pantallas no pide la clave de administracion"
    fi
else
    mal "falta main/portal/ota_pantalla.c (OTA de las pantallas)"
fi

echo "=== 3. Copias de cadenas sin limite (strcpy/strcat/sprintf con origen no literal) ==="
malas=$(grep -rnE '\b(strcpy|strcat|sprintf)\s*\(' main components --include="*.c" 2>/dev/null \
    | grep -v managed_components | grep -v espressif__ \
    | grep -vE '"[^"]*"\)' | head -8)
[ -z "$malas" ] && ok "ninguna copia sin limite con origen variable" || { mal "copias sin limite:"; echo "$malas" | sed 's/^/        /'; }

echo "=== 4. Memoria reservada sin comprobar (informativo) ==="
# Esta regla AVISA, no falla: es una heuristica y da falsos positivos (las
# comprobaciones con ESP_RETURN_ON_FALSE o a mas de 10 lineas no las ve). El
# analisis serio de memoria lo hace -fanalyzer: ANALYZE=1 scripts/build_p4.sh build
sin_check=0
for f in $(grep -rlE '(malloc|calloc|heap_caps_malloc|strdup)\(' main components --include="*.c" 2>/dev/null | grep -v managed_components | grep -v espressif__); do
    n=$(python3 - "$f" <<'PY'
import re, sys
lineas = open(sys.argv[1], encoding="utf8", errors="replace").read().splitlines()
malas = 0
for i, l in enumerate(lineas):
    # El lvalue entero, no solo la ultima palabra: `s->x = malloc(...)` se
    # comprueba con `if (!s->x)`, y buscar solo "x" no lo veia (7 falsos
    # positivos el 3-oct-2026, todos ellos con la comprobacion a la vista).
    m = re.search(r"([\w\->\.\[\]]+)\s*=\s*(?:\([^)]*\)\s*)?(malloc|calloc|heap_caps_malloc|strdup)\s*\(", l)
    if not m: continue
    var, ctx = m.group(1).strip(), " ".join(lineas[i:i+10])
    esc = re.escape(var)
    # Sin \b final si acaba en ']': ahi el limite de palabra nunca casa.
    fin = "" if var.endswith("]") else r"\b"
    if not re.search(rf"(!\s*{esc}{fin}|{esc}\s*[!=]=\s*NULL|if\s*\(\s*{esc}\s*\)|ESP_RETURN_ON|ESP_GOTO_ON|assert|goto )", ctx):
        malas += 1
print(malas)
PY
)
    sin_check=$((sin_check + n))
done
[ "$sin_check" -eq 0 ] && ok "todas las reservas de memoria se comprueban" || printf '  AVISO %s reservas sin comprobacion cerca (revisar a mano; puede ser falso positivo)\n' "$sin_check"

echo "=== 5. El portal pide clave en todos los handlers ==="
# ANTES esto contaba cadenas: "esp_err_t handle_" por un lado y "REQUIRE_AUTH"
# por otro, y pedia que hubiera al menos tantas como handlers. Eso tiene DOS
# puntos ciegos, y por ellos se colo /ota_aviso sin credenciales hasta la
# auditoria del 13-oct-2026:
#   1) un handler que no se llame handle_* (ota_aviso_post) no se contaba;
#   2) cada REQUIRE_AUTH de mas tapaba a un handler sin ella (hoy: 41 cadenas
#      para 37 handlers, asi que el ">=" pasaba siempre).
# Ahora se recorren los REGISTROS de verdad: por cada httpd_register_uri_handler
# se saca el nombre del handler y se comprueba que su cuerpo (o el de una macro
# que lo envuelva) lleve REQUIRE_AUTH. Los del portal cautivo se excluyen a
# proposito: romperian la deteccion de portal.
# OJO CON LA VENTANA: antes se miraban "las 12 lineas siguientes al prototipo" y
# eso da FALSO NEGATIVO cuando el handler es corto -- la ventana se solapa con el
# handler siguiente y caza SU REQUIRE_AUTH. Demostrado en la revision del
# 13-oct-2026: quitando el de handle_data_frigo_tar (que esta a 3 lineas del de
# bateria) la regla seguia diciendo OK. Ahora se delimita el CUERPO de verdad,
# con awk, desde la firma hasta la llave que la cierra.
sin_auth=""
for h in $(grep -rhoE '\.handler[[:space:]]*=[[:space:]]*[A-Za-z_][A-Za-z0-9_]*' main/portal/*.c \
           | sed 's/.*=[[:space:]]*//' | sort -u); do
    case "$h" in
        handle_captive_redirect) continue ;;   # portal cautivo: a proposito
    esac
    if ! awk -v fn="$h" '
        index($0, "esp_err_t " fn "(httpd_req_t") > 0 { dentro = 1 }
        dentro {
            # Tres formas validas de pedir la clave: las dos macros y la
            # llamada directa que usan los que necesitan su propio aviso
            # (borrar un viaje, subir el firmware de una pantalla).
            if (index($0, "REQUIRE_AUTH") > 0 ||
                index($0, "check_basic_auth_strict_aviso") > 0) { encontrado = 1 }
            n = gsub(/\{/, "{"); m = gsub(/\}/, "}")
            llaves += n - m
            if (llaves <= 0 && index($0, "}") > 0) { dentro = 0 }
        }
        END { exit encontrado ? 0 : 1 }
    ' main/portal/*.c; then
        sin_auth="$sin_auth $h"
    fi
done
if [ -z "$sin_auth" ]; then
    ok "todos los handlers registrados piden clave (salvo el del portal cautivo)"
else
    mal "handlers registrados SIN clave:$sin_auth"
fi

echo "=== 6. La SD: transporte, reloj y el C6 mientras se identifica ==="
# Cada regla existe por algo medido el 2-oct-2026:
#   - con la SD en SPI a 20 MHz la lectura cruda era 14x mas lenta y la escritura
#     se quedaba en 0,13 MB/s (inviable para fotos/video)
#   - con el C6 VIVO de la sesion anterior (un reinicio de la P4 no lo resetea) el
#     montaje fallaba 3 de 3 intentos con ESP_ERR_TIMEOUT en ACMD41; con el C6 en
#     reset durante la identificacion monta a la primera (6/6 y 23 arranques)
DL=components/datalogger/datalogger.c
grep -qE 'host\.slot[[:space:]]*=[[:space:]]*SDMMC_HOST_SLOT_0' "$DL" \
    && ok "la SD va por SDMMC en el slot 0" || mal "la SD no usa SDMMC_HOST_SLOT_0"
grep -qE 'max_freq_khz[[:space:]]*=[[:space:]]*SDMMC_FREQ_HIGHSPEED' "$DL" \
    && ok "la SD pide 40 MHz (divisores por slot en IDF 5.5.6, no toca el reloj del C6)" \
    || mal "la SD no pide SDMMC_FREQ_HIGHSPEED (se espera la configuracion probada a 40 MHz)"
grep -q "slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP" "$DL" \
    && ok "pull-ups internos en las lineas de la SD" || mal "sin SDMMC_SLOT_FLAG_INTERNAL_PULLUP"
grep -q "slot_config.width = (i < 2) ? 4 : 1" "$DL" \
    && ok "bus de 4 bits (con 1 bit de reserva en el 3er intento)" || mal "no monta a 4 bits"
grep -q "c6_en_reset(true)" "$DL" && grep -q "c6_en_reset(false)" "$DL" \
    && ok "C6 en reset mientras se identifica la SD, y suelto despues" \
    || mal "falta el C6 en reset (o soltarlo) durante la identificacion de la SD"
# El reintento tiene que cortar la corriente MAS que el arranque: medido el
# 2-oct-2026, con la tarjeta en mal estado fallaron los 3 intentos (send_scr
# 0x107) y cada reintento volvia a cortar 300 ms. Repetir el mismo corte no
# aporta nada; 1500 ms dan tiempo al reset del controlador de la tarjeta.
a=$(grep -oE '#define SD_CORTE_ARRANQUE_MS +[0-9]+' "$DL" | grep -oE '[0-9]+')
b=$(grep -oE '#define SD_CORTE_REINTENTO_MS +[0-9]+' "$DL" | grep -oE '[0-9]+')
if [ -n "$a" ] && [ -n "$b" ]; then
    [ "$b" -gt "$a" ] && ok "el reintento corta la corriente mas que el arranque ($b > $a ms)" \
        || mal "el reintento corta lo mismo o menos que el arranque ($b <= $a ms)"
else
    mal "no encuentro SD_CORTE_ARRANQUE_MS/SD_CORTE_REINTENTO_MS en datalogger.c"
fi

echo "=== 7. Lectura de la SD: bufer de stdio y lectores de historicos ==="
# Medido el 2-oct-2026: con CONFIG_FATFS_VFS_FSTAT_BLKSIZE=0 (512 B en la
# practica) cada fread/fgets pedia UN SECTOR por transaccion y la lectura por
# fichero se quedaba en 0,30 MB/s. Con 16 KB sube a 2,0 MB/s (fread) y abre un dia
# de bateria en ~1 s. Y los historicos se leen por bloques (no fgets) porque el
# recorrido linea a linea costaba 5x mas.
if [ -f "$H" ]; then
    v=$(grep -E "^#define CONFIG_FATFS_VFS_FSTAT_BLKSIZE " "$H" | awk '{print $3}')
    [ "${v:-0}" -ge 8192 ] && ok "bufer de stdio de la SD = ${v} B (>=8192)" \
        || mal "CONFIG_FATFS_VFS_FSTAT_BLKSIZE=${v:-?}: la lectura de ficheros vuelve a ir sector a sector"
fi
LB=main/log_browser.c
grep -qE 'lb_linea\(' "$LB" && grep -qE 'lb_abrir\(' "$LB" \
    && ok "los historicos se leen por bloques (lb_abrir/lb_linea)" \
    || mal "log_browser.c no lee por bloques"
grep -vE '^[[:space:]]*(/\*|\*|//)' "$LB" | hay '\b(fgets|sscanf)[[:space:]]*\(' \
    && mal "log_browser.c ha vuelto a fgets/sscanf por linea (5x mas lento)" \
    || ok "sin fgets ni sscanf en el camino de lectura"
for f in components/datalogger/datalogger.c components/battery_history/battery_history.c main/ne185_vlog.c; do
    grep -qE 'fclose\(.*\)[[:space:]]*!=[[:space:]]*0' "$f" \
        && ok "comprueba el fclose: $(basename $f)" \
        || mal "no comprueba el fclose (perdida silenciosa de muestras): $f"
done
grep -q 'snprintf(tmp, sizeof tmp, "%s.tmp", path)' main/screenshot.c \
    && grep -q 'fs_publicar_tmp(tmp, path)' main/screenshot.c \
    && grep -q 'unlink(tmp)' main/screenshot.c \
    && ok "la captura se escribe a .tmp y se publica con fs_publicar_tmp (no deja JPEG truncado)" \
    || mal "screenshot.c vuelve a escribir el JPEG final a medias"
grep -q 'snprintf(tmp, sizeof tmp, "%s.tmp", path)' components/camera/camera.c \
    && grep -q 'rename(tmp, path)' components/camera/camera.c \
    && ok "las fotos de vigilancia tambien se publican con .tmp + rename" \
    || mal "las fotos de vigilancia se escriben directas al nombre final"

echo "=== 8. La auditoria no puede estar mirando un BUILD VIEJO ==="
# Si el build es anterior al ultimo commit de codigo, todo lo de arriba habla de
# un firmware que ya no existe. Paso el 2-oct-2026: se auditaba build/ con horas
# de retraso respecto al codigo.
if [ -f "$H" ]; then
    # El centinela es el .bin y NO build/config/sdkconfig.h (11-dic-2026): ese
    # fichero solo se reescribe cuando cambia el sdkconfig, asi que un commit
    # que solo toca codigo lo dejaba atras y la auditoria se ponia en rojo con
    # el build al dia. El .bin se regenera en cada compilacion.
    CENTINELA=build/joint_spl_145_control.bin
    [ -f "$CENTINELA" ] || CENTINELA="$H"
    ultimo=$(git log -1 --format=%ct -- sdkconfig main components 2>/dev/null || echo 0)
    mtime=$(stat -c %Y "$CENTINELA" 2>/dev/null || echo 0)
    # release.sh corre esta bateria ANTES de crear el tag y de su build desde
    # cero (si no, el tag quedaria huerfano al abortar), asi que ahi el build/
    # del release anterior siempre es viejo. En ese caso se salta SOLO esta
    # regla, y release.sh vuelve a auditar ENTERA justo despues de compilar
    # (11-dic-2026: sin esto, todo release con commits nuevos abortaba aqui).
    if [ "${AUDITAR_SIN_BUILD_VIEJO:-0}" = 1 ]; then
        echo "  (aviso) build viejo a proposito: release.sh audita despues de compilar"
    elif [ "$ultimo" -gt 0 ] && [ "$mtime" -lt "$ultimo" ]; then
        mal "el build es MAS VIEJO que el ultimo commit de codigo: recompila (scripts/build_p4.sh o release.sh) antes de auditar"
    else
        ok "el build es posterior al ultimo commit de codigo"
    fi
fi

echo "=== 9. mini_proto.h igual que la 5\" (si esta al lado) ==="
# El 2-oct-2026 el CI de la cabina fallo porque se publico la cabina 70 s antes
# que el cambio del P4: el protocolo se sincroniza A MANO. La 3,5" ya no es par
# (09-nov-2026): el unico satelite es la 5".
if [ -f ../cabina5/main/net/mini_proto.h ]; then
    diff -q main/net/mini_proto.h ../cabina5/main/net/mini_proto.h >/dev/null 2>&1 \
        && ok "mini_proto.h identico en p4 y cabina5" \
        || mal "mini_proto.h DISTINTO entre la P4 y la 5\" (sincronizar a mano)"
else
    echo "  (sin el repo de la cabina5 al lado: se omite)"
fi

echo "=== 10. dependencies.lock sin rutas de esta maquina ==="
# Un build local reescribe dependencies.lock con la ruta ABSOLUTA del espejo
# (~/.scratch/victron) y con eso el CI de GitHub falla: la entrada de esp_hosted
# tiene que quedar RELATIVA (components/espressif__esp_hosted). Leccion del
# CLAUDE.md del proyecto; los scripts de build ya lo revierten, esto lo vigila.
# Lo que rompe el CI es que se COMMITEE con ruta absoluta. El fichero de trabajo
# la lleva despues de cada build local (lo reescribe idf.py), y eso es normal:
# los scripts de build lo revierten antes de commitear.
if git show HEAD:dependencies.lock >/dev/null 2>&1; then
    if git show HEAD:dependencies.lock | hay "$HOME|/home/"; then
        mal "el dependencies.lock COMMITEADO lleva una ruta absoluta: el CI de GitHub fallara (usa rutas relativas)"
    else
        ok "el dependencies.lock commiteado solo tiene rutas relativas"
        grep -qE "$HOME|/home/" dependencies.lock 2>/dev/null \
            && echo "  (el de trabajo si lleva churn del ultimo build: git checkout -- dependencies.lock antes de commitear)"
    fi
fi

echo "=== 11. La camara: los ajustes que costaron medirlos (3-oct-2026) ==="
# Cada regla de aqui viene de un fallo MEDIDO con fotos reales del equipo, no de
# una preferencia. Si alguien los revierte sin medir, esto lo dice.
CAMJSON=components/ov02c10/cfg/ov02c10_default.json
# 1) Objetivo de brillo del AE: en 55 (el valor que traia) la cara salia muy
#    oscura (luma del parche de la cara 76 -> 137 al subirlo a 100). Por encima de
#    110 vuelve a quemar el canal rojo, porque el AWB lo levanta.
TARGET=$(python3 -c "import json;print(json.load(open('$CAMJSON'))['OV02C10']['agc']['luma_adjust']['target'])" 2>/dev/null)
if [ -n "$TARGET" ] && [ "$TARGET" -ge 70 ] && [ "$TARGET" -le 110 ]; then
    ok "objetivo de brillo del AE en rango util ($TARGET, entre 70 y 110)"
else
    mal "objetivo de brillo del AE fuera de rango ($TARGET): con 55 la cara sale oscura y por encima de 110 se satura el rojo"
fi
# 2) Ventana de puntos blancos del AWB, CENTRADA en el neutro real del sensor
#    (rg 0,53 / bg 0,64, medido el 3-oct-2026 con el techo blanco de referencia).
#    Historia de este numero, que costo tres vueltas:
#      - 0,573-0,9096 (heredada del SC2336): excluia el neutro real -> MAGENTA de
#        noche.
#      - 0,35-0,80 / 0,40-0,90 (centrada): bien de noche.
#      - 0,2-1,6 (v4.8, "abrirla a los pixeles calidos"): arreglo el rojo de dia
#        pero devolvio el magenta de noche -- medido el 4-oct-2026 en el mismo
#        salon: el TECHO BLANCO salia R/G=1,99 (magenta) y con la ventana centrada
#        sale R/G=0,98-1,03 en las dos luces (lampara calida y luz blanca fuerte).
#    O sea: ancha NO es mejor. Lo que arreglaba el rojo de dia era el objetivo del
#    AE (55 -> 100), no ensanchar la ventana.
read -r RGMIN RGMAX BGMIN BGMAX <<EOF
$(python3 -c "
import json;a=json.load(open('$CAMJSON'))['OV02C10']['awb']['range']
print(a['rg']['min'], a['rg']['max'], a['bg']['min'], a['bg']['max'])" 2>/dev/null)
EOF
if python3 -c "
import sys
rgmin,rgmax,bgmin,bgmax = float('$RGMIN'),float('$RGMAX'),float('$BGMIN'),float('$BGMAX')
# tiene que CONTENER el neutro real (0,53/0,64) y no ser un colador (0,2-1,6)
sys.exit(0 if rgmin>=0.3 and rgmin<=0.53 and rgmax>=0.64 and rgmax<=1.0
           and bgmin>=0.35 and bgmin<=0.64 and bgmax>=0.64 and bgmax<=1.1 else 1)
" 2>/dev/null; then
    ok "ventana del AWB centrada en el neutro real (R/G $RGMIN-$RGMAX, B/G $BGMIN-$BGMAX)"
else
    mal "ventana del AWB descentrada o demasiado ancha (R/G $RGMIN-$RGMAX, B/G $BGMIN-$BGMAX): si excluye el neutro (0,53/0,64) sale magenta, y si lo acepta TODO tambien (medido: techo R/G 1,99)"
fi
# 2b) El AE tiene que proteger las SOMBRAS, no las luces altas: la camara mira a
#     contraluz (lampara detras de la cabeza) y con high_light_priority el AE
#     daba 5x de peso a las zonas brillantes -> CARA EN Y=46 mientras la lampara
#     estaba en 215. Con low_light_priority: cara Y=93 y la lampara 159 (mismo
#     salon, misma luz, 4-oct-2026).
# 3) La foto pedida con la camara en reposo tiene que esperar a que la imagen este
#    asentada: sin eso se servia a mitad de convergencia del AE/AWB y con la MISMA
#    configuracion salia una foto buena y otra roja.
grep -q "firma_miniatura" components/camera/camera.c && grep -q "FOTO_ESPERA_ITER" components/camera/camera.c \
    && ok "la foto espera a que la imagen este asentada" \
    || mal "la foto se sirve sin esperar a que el AE/AWB asienten (salia buena o roja al azar)"
# 4) Recuperacion del sensor atascado POR SOFTWARE (4-oct-2026). Lo que cuesta
#    medir es el ORDEN: la tabla se escribe con el sensor PARADO (si no, la imagen
#    sale magenta y no vuelve), se respeta REG_END/DELAY como el driver, y despues
#    se reinicia la placa porque el AWB del ISP del P4 se queda desbocado.
OV=components/ov02c10/ov02c10.c
CAM=components/camera/camera.c
if grep -q "stream OFF" $OV && grep -q "OV02C10_REG_END" $OV && grep -q "OV02C10_REG_DELAY" $OV; then
    ok "la recuperacion del sensor para el stream y respeta REG_END/DELAY"
else
    mal "la recuperacion escribe la tabla con el sensor emitiendo o se salta REG_END/DELAY (sale magenta y no vuelve)"
fi
if grep -q "ov02c10_recover_over_i2c" $CAM && grep -q "s_cam_pausa = true" $CAM; then
    ok "el bucle de captura se PAUSA antes de tocar el sensor"
else
    mal "se toca el sensor con el bucle corriendo: el AE del ISP escribe a la vez y el sensor deja de responder (PID=0x0)"
fi
# 5) Tras recuperar el sensor hay que REARMAR EL IPA (AWB/AE) o la imagen queda
#    magenta. Desde la v4.16 eso se hace EN CALIENTE con
#    esp_video_isp_pipeline_set_ipa_config() -- crea un pipeline IPA nuevo con la
#    configuracion del JSON y lo intercambia con el vivo --, medido el 4-oct-2026:
#    el techo blanco quedo en R/G 1,03-1,04 justo despues y aguanto estable, en
#    11 ms y SIN reiniciar (antes: reinicio de placa, ~85 s sin AP y sin
#    vigilancia). El reinicio queda SOLO como respaldo si el rearme falla o si la
#    imagen sigue roja, con tope por encendido (contador en memoria RTC).
# OJO: se busca la LLAMADA (con su argumento), no el nombre suelto: en la primera
# version de esta regla el nombre aparecia tambien en un comentario y la regla
# pasaba con la llamada borrada.
if grep -q "esp_video_isp_pipeline_set_ipa_config(cfg)" $CAM && grep -q "esp_ipa_pipeline_get_config(CAM_IPA_SENSOR)" $CAM; then
    ok "tras recuperar rearma el IPA EN CALIENTE (sin reiniciar la placa)"
else
    mal "no rearma el IPA tras recuperar: la imagen se queda magenta hasta reiniciar"
fi
if grep -q "esp_restart()" $CAM && grep -q "s_reinicios_recup < CAM_REINICIOS_MAX" $CAM \
   && grep -q "RTC_NOINIT_ATTR" $CAM \
   && grep -q "(ahora - s_cam_recuperado_ms) < CAM_ROJO_VENTANA_MS" $CAM; then
    ok "el reinicio queda de RESPALDO (con tope por encendido y solo tras recuperar)"
else
    mal "falta el respaldo de reinicio, su tope o la ventana tras recuperar (bucle de reinicios o magenta sin salida)"
fi
if grep -q "if (s_cam_corrupta)" $CAM; then
    ok "mientras la imagen esta corrupta NO se sirven fotos"
else
    mal "se sirven fotos de un sensor corrupto: ~350 KB de ruido a la galeria y a la app"
fi
# 6) De noche el grano alto NO es corrupcion: si la ganancia del sensor esta
#    alta (poca luz), el detector no debe marcar "corrupta" ni lanzar la
#    recuperacion. Sin esto, al quedarse la habitacion a oscuras la camara se
#    declaraba corrupta y /snapshot quedaba en 503 hasta reiniciar (medido el
#    01-dic-2026).
#    OJO CON LA LECTURA (A1-N1, auditoria del 07-dic-2026): esp_video escribe
#    el valor de V4L2_CID_GAIN en ctrl.value, NO por el puntero (.p_u8 y value
#    son la misma union). Con .p_u8 la ganancia salia -1 SIEMPRE y el gate no
#    existia; el grep de antes no lo podia ver. Ahora la lectura vive en
#    cam_ganancia.c y la vigila un test de host con un doble de ioctl
#    (test/test_cam_ganancia.c, en test/run.sh). Aqui, ademas, se prohibe .p_u8.
CAMGAN=components/camera/cam_ganancia.c
if grep -q "cam_ganancia_indice" $CAM && grep -q "V4L2_CID_GAIN" $CAMGAN \
   && grep -q "CAM_GRANO_GAIN_OSCURO" $CAM; then
    if grep -q '\.p_u8[[:space:]]*=' "$CAMGAN"; then
        mal "la ganancia se pide con .p_u8: esp_video escribe en ctrl.value y el gate de noche se queda en -1 SIEMPRE (usa .value)"
    else
        ok "la noche (ganancia alta) no se confunde con un sensor corrupto"
    fi
else
    mal "sin el gate de ganancia, la camara a oscuras se declara corrupta y /snapshot queda en 503"
fi
if grep -q "const bool rojo = !oscuro" $CAM; then
    ok "en poca luz tampoco se avisa de imagen roja (el AWB no es fiable)"
else
    mal "en poca luz el aviso de imagen roja salta por ruido y el portal dice 'reiniciando' sin reiniciar"
fi

AEMODE=$(python3 -c "import json;print(json.load(open('$CAMJSON'))['OV02C10']['agc'].get('mode',''))" 2>/dev/null)
if [ "$AEMODE" = "low_light_priority" ]; then
    ok "el AE protege las SOMBRAS (mode=$AEMODE): la cara a contraluz no queda negra"
else
    mal "el AE esta en modo '$AEMODE': con las luces altas prioritarias la cara a contraluz se queda en sombra (medido: Y=46 frente a 93)"
fi

echo "=== 12. Guia de estilo de la UI (docs/GUIA_ESTILO.md) ==="
# Decidida el 4-oct-2026 midiendo las 24 pantallas con /captura?n=<i>.
# 1) UNA familia (Inter) y cinco papeles: en el codigo de UI no puede aparecer
#    el nombre de una fuente del SDK. Ojo: fonts_es.h aliasa los nombres planos
#    a Inter, asi que un uso suelto NO se ve como fallo en pantalla -- hasta que
#    alguien lo ponga en un fichero que no incluya esa cabecera. Por eso la regla
#    es sobre el CODIGO: se escribe el papel (UI_FONT_*), no el fichero.
FONTSDK=$(grep -rhoE "lv_font_montserrat_[0-9]+([^_0-9]|$)" main/ui main/ui.c --include=*.c --include=*.h 2>/dev/null | wc -l)
if [ "$FONTSDK" -eq 0 ]; then
    ok "la UI usa los papeles de la guia (UI_FONT_*), no fuentes del SDK"
else
    mal "$FONTSDK usos de fuente del SDK en la UI: escribe el papel (UI_FONT_DISPLAY/TITLE/VALUE/TEXT/SMALL)"
fi

# 1b) Y ADEMAS el alias tiene que ser VISIBLE en la UNIDAD DE COMPILACION que usa
#     el nombre (16-oct-2026). La regla de arriba mira main/ui y main/ui.c; un
#     fichero NUEVO fuera de ahi (o un include que se cae) puede escribir
#     lv_font_montserrat_20 sin que fonts_es.h llegue a verlo, y entonces tira de
#     la Montserrat del SDK: el texto sale al tamaño LITERAL y no falla nada al
#     compilar. Es exactamente lo que paso en la cabina de 5" ese dia
#     (capture_carousel.c). Se resuelve el grafo de #include de cada .c de main/
#     (menos main/fonts/, que SI puede usar la del SDK como .fallback a proposito)
#     y se exige que el #define sea alcanzable desde ahi.
SINALIAS="$(python3 - <<'PYFUENTES'
import pathlib, re
TXT = {}
def txt(p):
    p = str(p)
    if p not in TXT:
        try: TXT[p] = pathlib.Path(p).read_text(errors='ignore')
        except OSError: TXT[p] = ''
    return TXT[p]
def limpia(t):
    t = re.sub(r'/\*.*?\*/', ' ', t, flags=re.S)
    return re.sub(r'//[^\n]*', ' ', t)
raices = [pathlib.Path('main').resolve(), pathlib.Path('.').resolve()]
def alcanza(f):
    vistos, pila = set(), [pathlib.Path(f).resolve()]
    while pila:
        a = pila.pop()
        if a in vistos: continue
        vistos.add(a)
        for inc in re.findall(r'^\s*#\s*include\s+"([^"]+)"', txt(a), re.M):
            for base in [a.parent] + raices:
                c = base / inc
                if c.is_file():
                    pila.append(c.resolve()); break
    return vistos
defs = {}
for f in pathlib.Path('main').rglob('*'):
    if f.suffix in ('.c', '.h') and 'managed_components' not in str(f):
        for m in re.finditer(r'^\s*#\s*define\s+(lv_font_montserrat_(?:bold_)?[0-9]+)\b', txt(f), re.M):
            defs.setdefault(m.group(1), set()).add(f.resolve())
malos = []
for f in sorted(pathlib.Path('main').rglob('*.c')):
    if 'managed_components' in str(f) or 'main/fonts/' in str(f): continue
    usados = set(re.findall(r'\blv_font_montserrat_(?:bold_)?[0-9]+\b', limpia(txt(f))))
    if not usados: continue
    alc = alcanza(f)
    for u in sorted(usados):
        if not (defs.get(u, set()) & alc):
            malos.append('%s: %s' % (f, u))
print('; '.join(malos))
PYFUENTES
)"
if [ -z "$SINALIAS" ]; then
    ok "los nombres de fuente del SDK que se usan ven su alias en su unidad de compilacion"
else
    mal "fuente del SDK SIN alias visible (saldria al tamaño literal): $SINALIAS"
fi
# 1c) Y que las fuentes del proyecto traigan los acentos del castellano. Son
#     fuentes generadas a mano: si alguien las regenera con otro juego de
#     caracteres, "Configuración" se ve "Configuracin" y no falla nada. Se AVISA
#     (no se falla) porque hay fuentes de solo cifras/unidades a proposito.
FALTA_ACENTOS="$(python3 - <<'PYACENTOS'
import pathlib, re
ACENTOS = "áéíóúüñÁÉÍÓÚÑ¿¡"
malas = []
for f in sorted(pathlib.Path('main/fonts').glob('lv_font_*.c')):
    t = f.read_text(errors='ignore')
    cps = set()
    listas = {}
    for m in re.finditer(r'static const uint16_t (unicode_list_\d+)\[\]\s*=\s*\{(.*?)\};', t, re.S):
        listas[m.group(1)] = [int(x, 0) for x in re.findall(r'0x[0-9A-Fa-f]+|\b\d+\b', m.group(2))]
    patron = (r'\.range_start\s*=\s*(\d+)\s*,\s*\.range_length\s*=\s*(\d+)'
              r'[^}]*?\.unicode_list\s*=\s*(\w+)[^}]*?\.type\s*=\s*(LV_FONT_FMT_TXT_CMAP_\w+)')
    for m in re.finditer(patron, t, re.S):
        ini, largo, lista, tipo = int(m.group(1)), int(m.group(2)), m.group(3), m.group(4)
        if 'SPARSE' in tipo and lista in listas:
            cps |= {ini + v for v in listas[lista]}
        else:
            cps |= set(range(ini, ini + largo))
    faltan = ''.join(c for c in ACENTOS if ord(c) not in cps)
    if faltan:
        malas.append('%s (%s)' % (f.name, faltan))
print('; '.join(malas))
PYACENTOS
)"
if [ -n "$FALTA_ACENTOS" ]; then
    echo "  (aviso) fuentes sin algun acento del castellano (vale si son de cifras/unidades): $FALTA_ACENTOS"
fi
# 2) Paleta CERRADA: el unico sitio con lv_color_hex(0x...) es ui_style.h (donde
#    se DEFINEN los tokens). Empezó siendo un tope (203 literales en 18 ficheros,
#    4-oct-2026) y el 4-oct por la noche ya es 0: los 59 colores distintos que
#    habia repartidos se colapsaron a los 14 tokens (tabla de equivalencias en
#    docs/GUIA_ESTILO.md §2, aplicada con /tmp/mapeo_color.py).
COLORLIT=$(grep -rhoE "lv_color_hex\(0x" main/ui main/ui.c --include=*.c --include=*.h \
           --exclude=ui_style.h 2>/dev/null | wc -l)
if [ "$COLORLIT" -eq 0 ]; then
    ok "paleta cerrada: 0 literales de color fuera de ui_style.h"
else
    mal "$COLORLIT literales de color fuera de ui_style.h: usa los tokens (la paleta es cerrada)"
fi
# 3) REJILLA de 4 px: los pads/radios escritos a mano tienen que estar en la
#    escala (0 = sin relleno, 4/8/12/16/20/24), no en 2, 6, 10, 14... El 4-oct-2026
#    habia 93 usos fuera (39 de 10, 20 de 6, 9 de 14, 7 de 3...): se redondearon y
#    la unica excepcion es LV_RADIUS_CIRCLE para las pildoras (radius = h/2).
#    (La excepcion del pad_top 40 del Congelador se retiro el 12-dic-2026: el
#    rediseno del 6-nov dejo esa tarjeta con pad 12/24 y ya no habia ningun 40;
#    mantenerla permitia que volviera un valor fuera de la rejilla sin avisar.)
#    Segunda excepcion declarada (09-nov-2026): el pad_bottom de las TRES
#    columnas de la vista principal. Es 1 px a proposito y medido: la tarjeta
#    queda 1 px mas alta que la zona visible de la pestaña y sin ese pixel el
#    filo inferior se sale y la tarjeta se ve SIN linea abajo (lo reporto el
#    dueño: "las cards solar, bateria y dc/dc no tienen la parte inferior de su
#    borde"). Se excluyen EXACTAMENTE esas tres lineas, con nombre y valor, y
#    nada mas: cualquier otro pad de 1 sigue siendo un fallo.
FUERA=$(grep -rhoE "lv_obj_set_style_(pad_[a-z]+|radius)\([^,]+, *-?[0-9]+" main/ui main/ui.c --include=*.c \
        | grep -vE "lv_obj_set_style_pad_bottom\(col_(left|center|right), *1$" \
        | grep -oE ", *-?[0-9]+$" | tr -d ' ,' \
        | awk '$1!=0 && $1!=4 && $1!=8 && $1!=12 && $1!=16 && $1!=20 && $1!=24' | wc -l)
if [ "$FUERA" -eq 0 ]; then
    ok "medidas en la rejilla de 4 px (0/4/8/12/16/20/24)"
else
    mal "$FUERA medidas fuera de la rejilla (2, 6, 10, 14...): usa la escala de ui_style.h o LV_RADIUS_CIRCLE"
fi
# 3b) Lo mismo para los ALTOS escritos a mano (lv_obj_set_height): 0 (oculto) y 1
#     (linea separadora) son estructurales; el resto, multiplo de 4. El 4-oct-2026
#     habia 26 (sliders), 38, 42, 46, 50, 54, 58 y 90; ahora 24/40/44/48/56/88 y
#     los papeles tienen token (UI_ROW_H, UI_TAB_H, UI_SLIDER_H, UI_HEADER_H).
ALTOS=$(grep -rhoE "lv_obj_set_height\([^,]+, *[0-9]+" main/ui main/ui.c --include=*.c \
        | grep -oE ", *[0-9]+$" | tr -d ' ,' | awk '$1!=0 && $1!=1 && $1%4!=0' | wc -l)
if [ "$ALTOS" -eq 0 ]; then
    ok "altos en la rejilla de 4 px (o 0/1 estructurales)"
else
    mal "$ALTOS altos fuera de la rejilla: usa un multiplo de 4 o el token del papel (UI_ROW_H/UI_TAB_H/UI_SLIDER_H)"
fi
# 4) Espaciado de letras: SOLO con los dos tokens, nunca un numero a mano. La
#    regla original (3-oct-2026) era "nada de letter_space", porque quedaba un
#    resto de versalitas suelto (la etiqueta "SATELITES" del GPS) que hacia que
#    esa etiqueta no se pareciera a las demas. El 06-nov-2026 el dueño aprobo el
#    acabado nuevo de la vista principal, que SI espacia los rotulos (titulos de
#    tarjeta y rotulos de los depositos en blanco, con las letras separadas), asi
#    que la regla pasa a ser la que de verdad importa: que ese valor sea un
#    token de ui_style.h (UI_LS_TITULO / UI_LS_AJUSTE) y no un numero que cada
#    vista elija. Se busca la LLAMADA (con parentesis), no la palabra: los
#    comentarios que lo explican no cuentan.
LETRA=$(grep -rhoE "lv_obj_set_style_text_letter_space\([^,]+, *-?[0-9]+" main/ui main/ui.c --include=*.c 2>/dev/null | wc -l)
USOS_LS=$(grep -rhoE "lv_obj_set_style_text_letter_space\(" main/ui main/ui.c --include=*.c 2>/dev/null | wc -l)
if [ "$LETRA" -eq 0 ] && [ "$USOS_LS" -gt 0 ]; then
    ok "rotulos espaciados con token (UI_LS_TITULO/UI_LS_AJUSTE), 0 numeros a mano"
elif [ "$USOS_LS" -eq 0 ]; then
    ok "sin espaciado de letras a mano"
else
    mal "$LETRA usos de letter_space con un numero a mano: usa UI_LS_TITULO o UI_LS_AJUSTE"
fi

echo "=== 13. Las respuestas del viaje dicen cuanto queda (o que es la NVS) ==="
CS="main/portal/config_server_viaje.c"
# Las cinco ops que usa la cabina responden SIEMPRE por responde_con_hueco() o
# responde_sin_sitio_nvs(): la pantalla lee el cuerpo para saber el hueco de la
# tarjeta, y una respuesta suelta se quedaria sin el dato (paso el 14-oct-2026:
# el sufijo se puso solo en inicio y descartar, y justo faltaba en los 507 de
# registro y fin, que son los que importan).
sueltas=$(awk '
  /^static esp_err_t op_(inicio|destino|fin|descartar|registro)\(/ { dentro=1 }
  dentro && /httpd_resp_sendstr\(req,/ { n++ }
  /^\}/ { dentro=0 }
  END { print n+0 }
' "$CS")
if [ "$sueltas" -eq 0 ]; then
    ok "las cinco ops usan responde_con_hueco()/responde_sin_sitio_nvs()"
else
    mal "hay $sueltas respuesta(s) de las ops del viaje que se saltan los helpers (la pantalla se queda sin el hueco)"
fi
if grep -q 'responde_sin_sitio_nvs(req,' "$CS"; then
    ok "los 507 de NVS se distinguen de los de la tarjeta"
else
    mal "los 507 de NVS no se distinguen: la pantalla diria que queda sitio cuando lo que falla es la NVS"
fi

echo "=== 14. Claves: descargas con la del portal, firmware con la de admin ==="
# 9-nov-2026: el dueño abrio "Logs bateria" en la app y salio "El P4 no acepta la
# clave (responde 401)" con la clave buena: `fetchCsv` mandaba la de
# ADMINISTRACION a /data/*.csv, que solo aceptaba la del PORTAL. Se arreglo en
# los dos lados y, de paso, al reves: la app mandaba la de admin en TODAS las
# descargas .tar aunque no hiciera falta.
#
# REGLA: las descargas de DATOS (los .csv/HTML de datos y los 8 .tar de frigo,
# bateria, solar, historico, viaje, capturas, vigilancia y logs) aceptan
# cualquiera de las dos claves, y la app manda la del portal. Lo que ESCRIBE
# firmware o entrega secretos (/ota, /api/pantalla/subir, /keys, /save y
# config.tar -- el backup que hay en la tarjeta SI puede llevar las AES, ver
# handle_data_config_tar) exige la de administracion.
#
# LA COMPROBACION ES POR FUNCION Y CON EL CODIGO, NO CON GREP: la version
# anterior contaba macros y se podia cumplir en falso con una linea comentada o
# redefiniendo la macro a nada. Esto quita comentarios y cadenas, saca el cuerpo
# de CADA handler por llaves y mira que llamada hace de verdad. Lo cazo la
# revision adversarial del 09-nov-2026.
if ! REV_AUTH=$(python3 - <<'PYAUTH'
import re

def quita_if0(t):
    """Fuera los bloques #if 0 ... #endif: lo que no se compila no protege."""
    out, i, n, prof = [], 0, len(t), 0
    while i < n:
        if t[i] == '#' and (i == 0 or t[i-1] == '\n'):
            m = re.match(r'#[ \t]*(if|ifdef|ifndef|else|elif|endif)\b[^\n]*', t[i:])
            if m:
                tok, linea = m.group(1), m.group(0)
                if prof == 0 and tok == 'if' and re.match(r'#\s*if\s+0\s*$', linea.rstrip()):
                    prof = 1
                    i += m.end()
                    continue
                if prof > 0:
                    if tok in ('if', 'ifdef', 'ifndef'):
                        prof += 1
                    elif tok == 'endif':
                        prof -= 1
                    i += m.end()
                    continue
                out.append(linea)
                i += m.end()
                continue
        if prof == 0:
            out.append(t[i])
        i += 1
    return ''.join(out)

def limpia(t):
    t = quita_if0(t)
    out, i, n = [], 0, len(t)
    while i < n:
        c = t[i]
        if c == '/' and i + 1 < n and t[i+1] == '/':
            while i < n and t[i] != '\n': i += 1
        elif c == '/' and i + 1 < n and t[i+1] == '*':
            i += 2
            while i + 1 < n and not (t[i] == '*' and t[i+1] == '/'): i += 1
            i += 2
        elif c in '"\'':
            q = c; i += 1
            while i < n and t[i] != q:
                i += 2 if t[i] == '\\' else 1
            i += 1
        else:
            out.append(c); i += 1
    return ''.join(out)

def cuerpos(txt):
    res, fuera = {}, limpia(txt)
    for m in re.finditer(r'^[A-Za-z_][\w \t\*]*?\b([A-Za-z_]\w*)\s*\([^;{}]*\)\s*\{', fuera, re.M):
        nombre = m.group(1)
        i, prof = m.end(), 1
        while i < len(fuera) and prof:
            if fuera[i] == '{': prof += 1
            elif fuera[i] == '}': prof -= 1
            i += 1
        res[nombre] = fuera[m.end():i-1]
    return res

tabla = [
    ('main/portal/charts_svg.c',
     ['handle_data_frigo', 'handle_data_frigo_csv', 'handle_data_ne185v_csv',
      'handle_data_bateria', 'handle_data_bateria_csv', 'handle_data_index'],
     'REQUIRE_AUTH_PORTAL_O_ADMIN(req)', 'REQUIRE_AUTH(req)'),
    ('main/portal/data_export_tar.c',
     ['handle_data_frigo_tar', 'handle_data_bateria_tar', 'handle_data_solar_tar',
      'handle_data_historico_tar', 'handle_data_viaje_tar', 'handle_data_capturas_tar',
      'handle_data_vigilancia_tar', 'handle_data_logs_tar'],
     'REQUIRE_AUTH_PORTAL_O_ADMIN(req)', 'REQUIRE_AUTH(req)'),
    ('main/portal/data_export_tar.c', ['handle_data_config_tar'],
     'REQUIRE_AUTH_STRICT(req)', None),
    ('main/portal/config_server.c', ['handle_ota_post'], 'REQUIRE_AUTH_STRICT(req)', None),
    ('main/portal/ota_pantalla.c', ['ota_pantalla_subir'], 'check_basic_auth_strict', None),
    ('main/portal/config_server.c', ['handle_keys'], 'REQUIRE_AUTH_STRICT(req)', None),
    ('main/portal/config_server.c', ['post_save'], 'REQUIRE_AUTH_STRICT(req)', None),
    ('main/portal/config_server.c', ['handle_api_perf'], 'REQUIRE_AUTH_STRICT(req)', None),
    # Nivel del termostato y media del congelador por nivel (13-dic-2026): son
    # datos del frigo, no secretos -> clave del portal.
    ('main/portal/config_server.c', ['handle_api_frigo_termo'],
     'REQUIRE_AUTH(req)', None),
    # La descarga del JSON de los historicos (10-dic-2026): datos, no secretos.
    ('main/portal/config_server.c', ['handle_data_historicos_json'],
     'REQUIRE_AUTH_PORTAL_O_ADMIN(req)', 'REQUIRE_AUTH(req)'),
]

fallos = []
for fichero, handlers, obliga, prohibido in tabla:
    cs = cuerpos(open(fichero, encoding='utf-8', errors='ignore').read())
    for h in handlers:
        c = cs.get(h)
        if c is None:
            fallos.append('%s: no encuentro el handler %s' % (fichero, h))
        elif obliga not in c:
            fallos.append('%s: %s no llama a %s' % (fichero, h, obliga))
        elif prohibido and prohibido in c:
            fallos.append('%s: %s tiene tambien %s' % (fichero, h, prohibido))
        elif re.search(r'\bif\s*\(\s*0\s*\)', c):
            fallos.append('%s: %s mete la comprobacion en un if (0)' % (fichero, h))

# Las macros tienen que LLAMAR y CORTAR: una macro que llama pero no devuelve
# deja pasar la peticion igual (lo demostro la revision del 09-nov-2026).
# A4: la macro no se puede redefinir ni deshacer desde un .c
import glob
for f in glob.glob('main/**/*.c', recursive=True) + glob.glob('main/**/*.h', recursive=True):
    if f.endswith('config_server_internal.h'):
        continue
    t = open(f, encoding='utf-8', errors='ignore').read()
    if re.search(r'#\s*(undef|define)\s+REQUIRE_AUTH', t):
        fallos.append('%s: redefine/deshace REQUIRE_AUTH (la puerta se apaga desde ahi)' % f)

h = open('main/portal/config_server_internal.h', encoding='utf-8').read()
for macro, llama in (('REQUIRE_AUTH_PORTAL_O_ADMIN', 'check_basic_auth_portal_o_admin(req)'),
                     ('REQUIRE_AUTH_STRICT', 'check_basic_auth_strict(req)')):
    m = re.search(r'#define\s+' + macro + r'\(req\)(.*?)(?=\n#|\Z)', limpia(h), re.S)
    if not m:
        fallos.append('config_server_internal.h: no existe la macro ' + macro)
    elif llama not in m.group(1):
        fallos.append('config_server_internal.h: %s no llama a %s (macro vacia?)' % (macro, llama))
    elif 'return ESP_OK' not in m.group(1):
        fallos.append('config_server_internal.h: %s llama pero NO corta (falta el return ESP_OK)' % macro)

# Que la puerta de verdad compare: ni un return ESP_OK a la primera (A5), ni un
# estricto que compare contra la cabecera del portal (V4).
a = cuerpos(open('main/portal/config_server_auth.c', encoding='utf-8').read())
ca = a.get('auth_comprueba', '')
if not re.search(r'\bauth_equal_ct\s*\(', ca):
    fallos.append('config_server_auth.c: auth_comprueba no compara cabeceras')
if re.match(r'\s*return\s+ESP_OK\s*;', ca):
    fallos.append('config_server_auth.c: auth_comprueba devuelve ESP_OK antes de comprobar nada')
cs_ = a.get('check_basic_auth_strict', '')
if 's_admin_header' not in cs_:
    fallos.append('config_server_auth.c: check_basic_auth_strict no usa la cabecera de administracion')
if 's_admin_header' not in a.get('check_basic_auth_strict_aviso', '') + ca:
    fallos.append('config_server_auth.c: el nivel estricto no menciona s_admin_header')
for fn in ('check_basic_auth_portal_o_admin', 'check_basic_auth_strict',
           'check_basic_auth_strict_aviso', 'check_basic_auth'):
    c = a.get(fn)
    if c is None:
        fallos.append('config_server_auth.c: no encuentro %s' % fn)
    elif 'auth_comprueba' not in c and 'check_basic_auth' not in c:
        fallos.append('config_server_auth.c: %s no comprueba nada' % fn)
c = a.get('check_basic_auth_portal_o_admin', '')
if 'PORTAL_REQUIRE_BASIC_AUTH' in c and 'check_basic_auth_strict' not in c:
    fallos.append('config_server_auth.c: con PORTAL_REQUIRE_BASIC_AUTH=0 las descargas quedarian abiertas')

print('; '.join(fallos))
PYAUTH
); then
    mal "no se pudo ejecutar el comprobador de claves (falta python3 o algun fichero): NO se da por bueno"
    REV_AUTH="__error__"
    fallos=$((fallos+1))
fi
if [ "$REV_AUTH" = "" ]; then
    ok "cada handler pide la clave que le toca (9 .tar, 6 .csv, /ota, /keys, /save, /api/pantalla/subir)"
elif [ "$REV_AUTH" != "__error__" ]; then
    mal "contrato de claves ROTO -> $REV_AUTH"
fi

echo "=== 13. El lector de la SD no se fuga (A4-05 / R-04) ==="
# Cada sd_reader_abrir() de un fichero tiene que tener su sd_reader_cerrar() en
# el MISMO fichero. No se exige igualdad porque un abrir puede tener varios
# cierres (una por salida: exito, error, sin memoria) y solo se ejecuta uno; lo
# que NO puede pasar es que haya mas abiertos que cierres -- que es exactamente
# la fuga que se colo en ota_pantalla.c (2 abrir / 1 cerrar). Que cada CAMINO
# cierre el suyo no se puede ver aqui: eso pide arnes o placa.
desbalance=""
for f in $(grep -rl 'sd_reader_abrir()' main components --include="*.c" 2>/dev/null \
           | grep -v 'components/camera/camera.c'); do
    a=$(grep -E 'sd_reader_abrir\(\)' "$f" | grep -vcE '^[[:space:]]*(\*|/\*|//)')
    c=$(grep -E 'sd_reader_cerrar\(\)' "$f" | grep -vcE '^[[:space:]]*(\*|/\*|//)')
    if [ "$a" -gt "$c" ]; then
        desbalance="$desbalance $f (abrir=$a cerrar=$c)"
    fi
done
if [ -z "$desbalance" ]; then
    ok "cada abrir del lector de SD tiene al menos un cerrar en su fichero"
else
    mal "lector de SD DESBALANCEADO (mas abrir que cerrar):$desbalance"
fi

echo "=== 15. Simbolos retirados: no vuelven (limpieza del 30-nov-2026 y 14-dic-2026) ==="
# Codigo muerto quitado en la limpieza del 30-nov-2026 (ver
# documentacion/AUDITORIA_2026-11-30_CODIGO_MUERTO.md) y en la del 14-dic-2026
# (widget SOC viejo, getters de camara sin llamadores, bombonas_deshacer y el
# stub de hal_disable_nan_tsf, que en IDF 5.5.6 ya no referencia nadie). Si
# alguno reaparece es que se ha recuperado codigo viejo de una rama, o que se
# ha vuelto a escribir una funcion que ya no llama nadie: las dos cosas se dicen
# aqui y no dentro de seis meses. NO estan los que se conservan a proposito (por
# ejemplo watchdog_suspend_ex, los enganches de la maqueta o el simulador), que
# esos no se borraron.
# `grep -w` respeta el guion bajo: watchdog_suspend no casa con _ex, y
# p4_api_cuerpo_alarma no casa con _sentido, que es justo lo que se quiere.
RETIRADOS="alarma_silenciar_mask watchdog_suspend s_suspended sim_minuto_de_hoy ui_metric_set_value_font config_server_set_admin_credentials config_server_set_web_credentials frigo_set_assignment ui_battery_soc_create ui_battery_soc_set bombonas_deshacer camera_grano camera_rg hal_disable_nan_tsf"
resucitados=""
for s in $RETIRADOS; do
    hit=$(grep -rnwE "$s" main components --include="*.c" --include="*.h" 2>/dev/null | head -3)
    [ -n "$hit" ] && resucitados="$resucitados$hit
"
done
if [ -z "$resucitados" ]; then
    ok "ninguno de los simbolos retirados ha vuelto"
else
    mal "simbolos retirados que han vuelto:"
    printf '%s' "$resucitados" | sed 's/^/        /'
fi

echo "=== 16. La alarma de nivel: histeresis y acuse por episodio ==="
# 01-dic-2026, reportado por el dueno: con el deposito justo en el limite de
# reserva el chapoteo hace 0 -> 1/4 -> 0. El codigo viejo despejaba la alarma con
# el primer 1/4 (sin histeresis) y ADEMAS borraba el silencio del usuario, asi
# que el pitido volvia a los 5 min y podia estar sonando toda la noche. La
# maquina vive en main/alarma_logica.c y su prueba en test/test_alarma_logica.c.
# Estas reglas vigilan lo que no puede volver:
#   (a) que AGUA y GRISES se evaluen con la maquina y no con evaluar(),
#   (b) que la salida siga siendo MAS LARGA que la entrada (la histeresis),
#   (c) que la prueba siga registrada en test/run.sh.
AE=main/alarma_estado.c
ALH=main/alarma_logica.h
if grep -q 'alarma_nivel_eval(&s_nivel\[0\]' "$AE" && grep -q 'alarma_nivel_eval(&s_nivel\[1\]' "$AE"; then
    ok "agua y grises se evaluan con la maquina de nivel"
else
    mal "agua/grises no pasan por alarma_nivel_eval(): volveria el despeje por rebote simple"
fi
if grep -qE 'evaluar\(ALARMA_(AGUA|GRISES)' "$AE"; then
    mal "agua/grises vuelven a pasar por evaluar(): el despeje inmediato borraria el acuse"
else
    ok "evaluar() ya no toca agua ni grises (solo bateria y congelador)"
fi
if grep -qE 'REBOTE_(AGUA|GRISES)_MS' "$AE"; then
    mal "ha vuelto el rebote viejo (REBOTE_AGUA/GRISES) a alarma_estado.c: la histeresis esta en alarma_logica.c"
else
    ok "sin el rebote viejo en alarma_estado.c"
fi
if python3 -c "
import re
h = open('$ALH', encoding='utf-8').read()
def val(nombre):
    m = re.search(r'#define\s+' + nombre + r'\s+\(([^)]*)\)', h)
    return eval(m.group(1).replace('u', '')) if m else None
entrada, salida = val('ALARMA_NIVEL_ENTRADA_MS'), val('ALARMA_NIVEL_SALIDA_MS')
raise SystemExit(0 if entrada and salida and salida > entrada else 1)
"; then
    ok "la salida de la alarma es mas larga que la entrada (histeresis)"
else
    mal "ALARMA_NIVEL_SALIDA_MS <= ALARMA_NIVEL_ENTRADA_MS: un vaiven despejaria la alarma"
fi
grep -q 'test_alarma_logica' test/run.sh \
    && ok "la prueba de host de la alarma de nivel sigue en test/run.sh" \
    || mal "la prueba test_alarma_logica.c no esta registrada en test/run.sh"

echo "=== 17. El historico de bombonas no se cae de la pantalla ==="
# Pedido por el dueno (06-dic-2026): en Ajustes -> Autocaravana -> Bombonas, un
# boton que lleve al historico de cambios y de compras. Los cambios salen de la
# NVS y las compras de los bombonas.csv de la SD; el parser puro de esas filas
# esta en data/bombona_csv.c. Estas reglas vigilan que la cadena siga entera:
# boton -> pantalla -> lectura de compras -> prueba de host.
grep -q 'ui_show_bombona_historial' main/ui/settings/bombona_card.c \
    && ok "la tarjeta de la bombona abre el historico" \
    || mal "la tarjeta de la bombona NO abre el historico (falta el boton o el callback)"
grep -q 'bombonas_compras_cargar' main/data/bombonas.c \
    && ok "las compras se leen de la SD (bombonas_compras_cargar)" \
    || mal "no hay lector de compras en bombonas.c: la pantalla solo veria los cambios"
grep -q 'bombona_csv_fila' main/data/bombonas.c \
    && ok "las compras se leen con el parser probado en host" \
    || mal "bombonas.c no usa bombona_csv_fila(): lo probado en host no seria lo que corre"
grep -q 'test_bombona_csv' test/run.sh \
    && ok "la prueba del parser de bombonas.csv sigue en test/run.sh" \
    || mal "la prueba test_bombona_csv.c no esta registrada en test/run.sh"
# Los dos historicos van a la NVS (pedido del dueno, 06-dic-2026): los cambios
# ya estaban; las compras se apuntan al recibir el apunte y se importan una vez
# de la tarjeta. Y el cambio se anota tambien en el diario del viaje.
grep -q 'bombonas_compra_apuntar' main/portal/config_server_viaje.c \
    && ok "las compras se apuntan en la NVS al recibir el apunte" \
    || mal "el portal NO apunta las compras en la NVS (solo quedarian en la SD)"
grep -q 'NVS_KEY_COMPRAS' main/data/bombonas.c \
    && ok "la NVS de bombonas guarda tambien las compras" \
    || mal "bombonas.c no guarda las compras en la NVS"
grep -q 'viaje_apunta_evento' main/data/bombonas.c \
    && ok "el cambio de bombona se anota en el diario del viaje" \
    || mal "el cambio de bombona NO se anota en el diario del viaje"
grep -q 'cambio_bombona' main/data/bombonas.c \
    && ok "el evento del diario se llama cambio_bombona" \
    || mal "el evento del diario del cambio no tiene nombre"

echo "=== 18. Un .tar que no puede leer la SD avisa (no cierra la conexion) ==="
# 06-dic-2026: la app daba "Connection closed before full header was received"
# al bajar /data/historico.tar. El handler ponia URL y tipo, y al fallar el
# opendir/readdir (tarjeta que se cae) devolvia ESP_FAIL ANTES del primer chunk:
# httpd cerraba sin cabeceras y el movil no podia distinguirlo de un servidor
# caido. Ahora se abre y se lee un directorio ANTES de anunciar nada y se
# contesta un 503 con el motivo.
grep -q 'tar_preflight_dirs' main/portal/data_export_tar.c \
    && ok "el .tar comprueba la SD antes de anunciar las cabeceras" \
    || mal "falta el preflight del .tar: un fallo de SD volveria a cerrar la conexion sin respuesta"
grep -q 'e_rd != 0' main/portal/data_export_tar.c \
    && ok "un error de readdir corta el .tar (no lo da por terminado)" \
    || mal "readdir NULL se sigue tratando como fin de directorio: un .tar parcial pareceria bueno"
grep -q 'tar_send_dirs(req, attach_name, dirs, prefixes, n)' main/portal/data_export_tar.c \
    && ok "tar_send_dirs es el unico camino de empaquetado" \
    || mal "ha cambiado la llamada de tar_send_dirs: revisa el preflight"

echo "=== 19. El historico de repostajes no se cae de la pantalla ==="
# 06-dic-2026: el historico de repostajes sigue el mismo camino que el de
# bombonas (NVS + importacion unica de la SD, pantalla con tabla propia). Estas
# reglas vigilan que la cadena siga entera; si alguien quita un eslabon, la
# pantalla se quedaria vacia o enseñaria datos que no son los probados en host.
grep -q 'ui_show_repostaje_historial' main/ui/settings/repostaje_card.c \
    && ok "la tarjeta de repostajes abre el historico" \
    || mal "la tarjeta de repostajes NO abre el historico (falta el boton o el callback)"
grep -q 'repostajes_cargar' main/ui/settings/repostaje_historial.c \
    && ok "la pantalla lee el historico con repostajes_cargar()" \
    || mal "la pantalla no usa el lector de repostajes"
grep -q 'repostaje_csv_fila' main/data/repostajes.c \
    && ok "repostajes.c usa el parser probado en host (repostaje_csv_fila)" \
    || mal "repostajes.c no usa repostaje_csv_fila(): lo probado en host no seria lo que corre"
grep -q 'test_repostaje_csv' test/run.sh \
    && ok "la prueba del parser de repostajes.csv esta en test/run.sh" \
    || mal "la prueba test_repostaje_csv.c no esta registrada en test/run.sh"
grep -q 'repostajes_apuntar' main/portal/config_server_viaje.c \
    && ok "el portal apunta los repostajes en la NVS al recibir el apunte" \
    || mal "el portal NO apunta los repostajes en la NVS (solo quedarian en la SD)"
grep -q 'NVS_KEY' main/data/repostajes.c \
    && ok "la NVS de repostajes tiene su blob propio" \
    || mal "repostajes.c no guarda nada en la NVS"
grep -q 'COL.*TOTAL\|PRECIO/L' main/ui/settings/repostaje_historial.c \
    && ok "la tabla enseña las cinco columnas pedidas (fecha, km, precio/L, litros, total)" \
    || mal "la tabla del historico no tiene las columnas pedidas"

echo "=== 20. Lapidas: un apunte borrado no puede resucitar ==="
# 10-dic-2026. Borrar un apunte lo quitaba de la NVS y de /sdcard/vehiculo/*.csv,
# pero su fila puede seguir en el repostajes.csv/bombonas.csv DE UN VIAJE, que es
# justo lo que recorre la importacion unica. En una placa con la NVS vacia -- o al
# cambiar la tarjeta -- el apunte volvia, con el gasto que el duenno habia
# quitado. La lapida (tipo, epoch) se guarda en la NVS y viaja en el JSON (v2).
# Estas reglas vigilan lo que se pierde sin ruido si alguien toca una punta:
#   - que los tres borrados dejen lapida,
#   - que TODOS los caminos de entrada la miren -- la importacion de los CSV y
#     del JSON, y las dos funciones de apuntar por las que entra el portal, que
#     no pasa por los CSV -- (si se anade uno y se olvida, el apunte vuelve y
#     nadie se entera hasta que aparece un gasto borrado),
#   - que el JSON la lleve y siga leyendo la v1,
#   - y que el servidor pesado tenga plaza para el handler nuevo.
if [ -f main/data/historicos_borrados.c ] && grep -q 'HIST_LAPIDAS_POR_TIPO' main/data/historicos_borrados.h; then
    ok "hay modulo de lapidas con tope por tipo"
else
    mal "falta el modulo de lapidas (main/data/historicos_borrados.c/.h)"
fi
# Si el comprobador ni siquiera arranca (falta python3, un fichero movido), NO se
# da por bueno: un vacio se leeria como "todo bien" (mismo criterio que la
# regla 14, que se cayo por esto en la revision del 09-nov-2026).
if ! LAPIDAS_FALLOS="$(python3 - <<'PYLAP'
import re, pathlib

def limpia(t):
    """Fuera comentarios y cadenas: una mencion en un comentario no protege."""
    out, i, n = [], 0, len(t)
    while i < n:
        c = t[i]
        if c == '/' and i + 1 < n and t[i+1] == '/':
            while i < n and t[i] != '\n': i += 1
        elif c == '/' and i + 1 < n and t[i+1] == '*':
            i += 2
            while i + 1 < n and not (t[i] == '*' and t[i+1] == '/'): i += 1
            i += 2
        elif c in '"\'':
            q = c; i += 1
            while i < n and t[i] != q:
                i += 2 if t[i] == '\\' else 1
            i += 1
        else:
            out.append(c); i += 1
    return ''.join(out)

def cuerpos(ruta):
    res, fuera = {}, limpia(pathlib.Path(ruta).read_text(errors='ignore'))
    for m in re.finditer(r'^[A-Za-z_][\w \t\*]*?\b([A-Za-z_]\w*)\s*\([^;{}]*\)\s*\{',
                         fuera, re.M):
        i, prof = m.end(), 1
        while i < len(fuera) and prof:
            if fuera[i] == '{': prof += 1
            elif fuera[i] == '}': prof -= 1
            i += 1
        res[m.group(1)] = fuera[m.end():i-1]
    return res

# fichero, funcion, LLAMADAS OBLIGATORIAS en su cuerpo. Se pide la llamada
# entera (con su tipo) y no el nombre suelto: si en historicos_sd_importar se
# quitara solo la de repostajes, el nombre seguiria apareciendo por la de
# compras y la regla diria OK con un camino sin proteger.
# Las funciones de APUNTAR se vigilan tambien porque son la puerta comun del
# apunte: el portal (config_server_viaje.c) las llama tal cual, sin pasar por los
# CSV, asi que la lapida tiene que mirarse dentro de ellas y no en el que llama.
tabla = [
    ('main/data/repostajes.c', 'repostajes_borrar',
     ['historicos_borrados_anotar(HIST_LAPIDA_REPOSTAJE']),
    ('main/data/repostajes.c', 'leer_fichero',
     ['historicos_borrados_esta(HIST_LAPIDA_REPOSTAJE']),
    ('main/data/repostajes.c', 'repostajes_apuntar',
     ['historicos_borrados_esta(HIST_LAPIDA_REPOSTAJE']),
    ('main/data/bombonas.c', 'bombonas_compra_borrar',
     ['historicos_borrados_anotar(HIST_LAPIDA_BOMBONA_COMPRA']),
    ('main/data/bombonas.c', 'bombonas_cambio_borrar',
     ['historicos_borrados_anotar(HIST_LAPIDA_BOMBONA_CAMBIO']),
    ('main/data/bombonas.c', 'compras_de_csv',
     ['historicos_borrados_esta(HIST_LAPIDA_BOMBONA_COMPRA']),
    ('main/data/bombonas.c', 'cambio_poner_impl',
     ['historicos_borrados_esta(HIST_LAPIDA_BOMBONA_CAMBIO']),
    ('main/data/bombonas.c', 'bombonas_compra_apuntar',
     ['historicos_borrados_esta(HIST_LAPIDA_BOMBONA_COMPRA']),
    ('main/data/historicos_sd.c', 'historicos_sd_importar',
     ['historicos_borrados_anotar(',
      'historicos_borrados_esta(HIST_LAPIDA_REPOSTAJE',
      'historicos_borrados_esta(HIST_LAPIDA_BOMBONA_COMPRA']),
    ('main/data/historicos_sd.c', 'construir_json',
     ['historicos_borrados_lista(']),
]
fallos, cache = [], {}
for fichero, fn, obliga in tabla:
    if fichero not in cache:
        try:
            cache[fichero] = cuerpos(fichero)
        except OSError:
            fallos.append('%s: no se puede leer' % fichero)
            cache[fichero] = {}
    c = cache[fichero].get(fn)
    if c is None:
        fallos.append('%s: no encuentro %s()' % (fichero, fn))
        continue
    for o in obliga:
        if o not in c:
            fallos.append('%s: %s() no usa %s' % (fichero, fn, o))
print('; '.join(fallos))
PYLAP
)"; then
    mal "no se pudo ejecutar el comprobador de lapidas (python3 o los ficheros): NO se da por bueno"
    LAPIDAS_FALLOS="__error__"
    fallos=$((fallos+1))
fi
if [ -z "$LAPIDAS_FALLOS" ]; then
    ok "los tres borrados dejan lapida y los caminos de entrada (CSV, JSON y portal) la miran"
elif [ "$LAPIDAS_FALLOS" != "__error__" ]; then
    mal "lapidas: $LAPIDAS_FALLOS"
fi
# El fichero tiene que llevarlas (clave "borrados") y seguir entendiendo la v1.
grep -q '\\"borrados\\"' main/data/historicos_sd.c \
    && ok 'el JSON lleva la clave "borrados"' \
    || mal 'el JSON ya no lleva la clave "borrados": el borrado no viajaria a la otra placa'
grep -qE '^#define HIST_VERSION[[:space:]]+2' main/data/historicos_sd.c \
    && ok "el fichero se escribe en v2" || mal "HIST_VERSION no es 2: la v2 trae las lapidas"
grep -q 'HIST_VERSION_MIN' main/data/historicos_sd.c \
    && ok "al leer se acepta tambien la v1 (una tarjeta de antes)" \
    || mal "no se acepta la v1: una tarjeta de antes dejaria de importarse"
# La descarga del portal: registrada en el pesado, como los .tar/.csv.
grep -q 'handle_data_historicos_json' main/portal/config_server.c \
    && grep -q 'registrar(server_heavy, &uri_data_hist_json)' main/portal/config_server.c \
    && ok "/data/historicos.json va en el servidor pesado (8081)" \
    || mal "/data/historicos.json no esta registrada en el servidor pesado"
grep -qF 'attachment; filename=\"historicos.json\"' main/portal/config_server.c \
    && grep -q 'application/json' main/portal/config_server.c \
    && ok "se descarga como historicos.json y con Content-Type de JSON" \
    || mal "la descarga del JSON no lleva nombre de fichero o tipo"
# Las plazas del servidor pesado: el dia que se pase una URI, desaparece sin mas
# sintoma que un 404 (registrar() lo grita en el log, pero solo en la placa).
plazas=$(grep -oE 'cfg_heavy\.max_uri_handlers[[:space:]]*=[[:space:]]*[0-9]+' main/portal/config_server.c | grep -oE '[0-9]+$')
puestas=$(grep -c 'registrar(server_heavy' main/portal/config_server.c)
if [ -n "$plazas" ] && [ "$plazas" -gt "$puestas" ]; then
    ok "el servidor pesado tiene plaza de sobra ($puestas URIs, $plazas plazas)"
else
    mal "max_uri_handlers del servidor pesado = ${plazas:-?} con $puestas URIs: la siguiente no cabria"
fi

echo "=== 21. La recogida de la tarjeta se ve SIN el cable puesto ==="
# 10-dic-2026. El resultado de la importacion de /sdcard/vehiculo/historicos.json
# solo salia por el log, o sea que el duenno se enteraba con la placa enchufada.
# Lo enseñan dos cosas, y las dos se pierden SIN RUIDO si alguien toca una punta:
#   - un aviso breve al arrancar, y SOLO cuando hay apuntes nuevos (si se
#     pintara siempre, saldria un cartel en cada arranque sin motivo);
#   - una linea fija en Ajustes -> Autocaravana -> Repostajes con cuantos
#     apuntes trajo la ultima recogida y a que hora, leidos de la NVS.
# Si la importacion deja de apuntar el resultado, la linea se queda en "--" para
# siempre y nadie se entera; si el aviso deja de quitarse solo, se queda tapando
# la pantalla hasta que alguien toque (que es justo lo que NO puede pasar los
# dias que el duenno no esta delante).
HS=main/data/historicos_sd.c
grep -q 'void historicos_sd_ultima' main/data/historicos_sd.h \
    && ok "historicos_sd_ultima() se declara en historicos_sd.h" \
    || mal "falta historicos_sd_ultima() en historicos_sd.h: la pantalla no tendria de donde leer"
grep -q '^void historicos_sd_ultima(int \*n, uint32_t \*epoch)' "$HS" \
    && ok "historicos_sd_ultima() esta definida" \
    || mal "historicos_sd_ultima() no esta definida en $HS (o ha cambiado la firma)"
grep -q '#define HIST_ULT_NS  "hist_sd"' "$HS" && grep -q 'apuntar_ultima(total)' "$HS" \
    && ok "la importacion apunta el resultado en la NVS (namespace hist_sd)" \
    || mal "la importacion NO apunta como fue: la linea de Ajustes se quedaria en '--'"
grep -q 'apuntar_ultima(0)' "$HS" \
    && ok "una recogida sin nada nuevo tambien se apunta (0 apuntes, no '--')" \
    || mal "una recogida sin apuntes no se apunta: '0 apuntes' y 'nunca leido' quedarian igual"
# Y las lineas en las que "no se apunta" (tarjeta que falla) siguen ahi: si
# alguien apuntara tambien en los return false, un fallo de tarjeta borraria la
# ultima recogida buena y la pantalla diria que no vino nada cuando no se pudo
# ni leer. Los dos "no es una recogida" del codigo son el porque.
grep -q 'no es una recogida' "$HS" \
    && ok "un fallo de tarjeta NO pisa la ultima recogida buena" \
    || mal "se ha perdido el criterio de no apuntar cuando la tarjeta falla"
grep -q 'historicos_sd_ultima' main/ui/settings/repostaje_card.c \
    && ok "Ajustes -> Autocaravana pinta la ultima recogida de la tarjeta" \
    || mal "la pantalla de Autocaravana NO lee historicos_sd_ultima()"
grep -q '%02d/%02d %02d:%02d' main/ui/settings/repostaje_card.c \
    && ok "la linea lleva fecha y hora (dd/mm HH:MM)" \
    || mal "la linea de la recogida no lleva fecha/hora con el formato pedido"
grep -q 'recogida de la tarjeta: --' main/ui/settings/repostaje_card.c \
    && ok "sin ninguna recogida la linea dice '--' (no un 0 enganoso)" \
    || mal "la linea no distingue 'nunca leido' de '0 apuntes'"
grep -q 'repostaje_tarjeta_refresh()' main/ui/settings/settings_panel.c \
    && ok "la linea se refresca con el timer de 1 s (la pagina se puede abrir antes de los ~14 s)" \
    || mal "nadie refresca la linea: abierta antes del arranque se quedaria en '--' para siempre"
grep -q 'void ui_aviso_breve(const char \*txt, uint32_t ms)' main/ui.h \
    && grep -q 'void ui_aviso_breve(const char \*txt, uint32_t ms)' main/ui.c \
    && ok "ui_aviso_breve() esta declarada en ui.h y definida en ui.c" \
    || mal "ui_aviso_breve() no cuadra entre ui.h y ui.c"
grep -q 'lv_timer_create(aviso_breve_fin_cb' main/ui.c \
    && ok "el aviso se quita solo (lv_timer), sin pedir ningun toque" \
    || mal "el aviso de arranque no se quita solo: se quedaria tapando la pantalla"
# El aviso va SOLO en la rama de "hay apuntes nuevos": con la llamada fuera de
# ese else-if, cada arranque pintaria un cartel aunque no hubiera nada. Se
# extrae el bloque contando llaves (no por cercania: el porque de dentro ocupa
# mas que cualquier ventana de lineas).
AVISO_BIEN="$(python3 - <<'PYAVISO'
import pathlib
t = pathlib.Path('main/main.c').read_text(errors='ignore')
i = t.find('else if (nuevas > 0)')
if i < 0:
    print('no')
else:
    k = t.index('{', i)
    prof, j = 0, k
    while j < len(t):
        if t[j] == '{': prof += 1
        elif t[j] == '}':
            prof -= 1
            if prof == 0: break
        j += 1
    print('si' if 'ui_aviso_breve(' in t[k:j] else 'no')
PYAVISO
)"
if [ "$AVISO_BIEN" = "si" ]; then
    ok "el aviso de arranque va dentro de 'nuevas > 0' (no en cada arranque)"
else
    mal "el aviso de arranque no esta en la rama de apuntes nuevos: saldria en cada arranque"
fi
grep -q 'apuntes de la tarjeta' main/main.c \
    && ok "el aviso de arranque dice cuantos apuntes vinieron de la tarjeta" \
    || mal "el aviso de arranque no dice cuantos apuntes vinieron"

echo "=== 22. Apuntar a mano un apunte (sin tactil y sin cable) ==="
# 11-dic-2026. Para cuando se olvida apuntar un repostaje o una bombona, o cuando
# el tactil de la P4 se rompe: la via es el PORTAL, que sigue sirviendo aunque el
# panel este muerto. Lo que se pierde SIN RUIDO si alguien toca una punta:
#   - los handlers dejan de pedir clave (o desaparecen del registro), y el apunte
#     queda abierto a cualquiera que entre al AP, o la pagina deja de existir;
#   - el POST deja de validar el TIPO o la FECHA: el tipo elige el nombre del
#     fichero y la fecha es la clave con la que se deduplica, asi que un apunte
#     con la fecha inventada entra en el historico y ya no hay forma de saber
#     cual es (la NVS guarda fechas, no ids);
#   - el apunte deja de ir a los DOS sitios (CSV + NVS): sale en Gastos pero no
#     en la pantalla, o al reves, o no viaja en la tarjeta;
#   - se cae el enlace de /data o del Dashboard: la pagina existe pero no se
#     llega a ella, que es justo lo que no se le puede pedir a alguien con la
#     pantalla rota (saberse la URL de memoria).
AP=main/portal/config_server_apunte.c
grep -q 'esp_err_t handle_api_apunte_manual_get(httpd_req_t' "$AP" \
    && grep -q 'esp_err_t handle_api_apunte_manual_post(httpd_req_t' "$AP" \
    && ok "estan los dos handlers del apunte a mano (la pagina y el POST)" \
    || mal "falta alguno de los dos handlers del apunte a mano ($AP)"
# La regla 5 ya recorre los handlers registrados, pero aqui se dice con nombre y
# apellidos: el que se deje un REQUIRE_AUTH se lleva el aviso en las dos.
for fn in handle_api_apunte_manual_get handle_api_apunte_manual_post; do
    if awk -v fn="$fn" '
        index($0, "esp_err_t " fn "(httpd_req_t") > 0 { dentro = 1 }
        dentro {
            if (index($0, "REQUIRE_AUTH") > 0) { encontrado = 1 }
            n = gsub(/\{/, "{"); m = gsub(/\}/, "}")
            llaves += n - m
            if (llaves <= 0 && index($0, "}") > 0) { dentro = 0 }
        }
        END { exit encontrado ? 0 : 1 }
    ' "$AP"; then
        ok "$fn() pide clave"
    else
        mal "$fn() se ha quedado SIN clave: cualquiera en el AP apuntaria gastos"
    fi
done
# Los dos en el servidor PESADO (8081), que es el unico que puede tardar en la SD.
grep -q 'registrar(server_heavy, &uri_apunte_pagina)' main/portal/config_server.c \
    && grep -q 'registrar(server_heavy, &uri_apunte_post)' main/portal/config_server.c \
    && ok "los dos van en el servidor pesado (8081): escribir en la SD no deja mudo /api/state" \
    || mal "los handlers del apunte a mano no estan registrados en el servidor pesado"
grep -q 'handle_api_apunte_manual_get' main/portal/config_server.c \
    && grep -q 'handle_api_apunte_manual_post' main/portal/config_server.c \
    && ok "config_server.c conoce los dos handlers (incluye config_server_apunte.h)" \
    || mal "config_server.c no declara los handlers del apunte a mano"
# Lo que valida el POST. Sin esto, un apunte mal tecleado entra igual y no hay
# forma de distinguirlo despues de uno bueno.
grep -q 'apunte_csv_hora(fecha, &epoch)' "$AP" \
    && ok "la fecha se valida con el parser probado en host (apunte_csv_hora)" \
    || mal "la fecha del apunte a mano no pasa por apunte_csv_hora(): entraria cualquier cosa"
grep -q 'tipo desconocido' "$AP" \
    && ok "el tipo se valida (repostaje / bombona_compra / bombona_cambio)" \
    || mal "el POST no rechaza un tipo que no sea de los tres"
grep -q 'return 400' "$AP" \
    && ok "un pedido que no cuadra se contesta 400" \
    || mal "no hay ningun 400: un apunte mal formado se apuntaria igual"
grep -q '\\"error\\"' "$AP" \
    && ok 'la respuesta de error lleva la clave "error" (la app puede decir que pasa)' \
    || mal 'la respuesta de error no lleva "error"'
grep -q '\\"epoch\\"' "$AP" \
    && ok 'la respuesta buena lleva "epoch" (la app puede comprobar la fecha)' \
    || mal 'la respuesta buena no lleva "epoch"'
# El formulario tiene que funcionar SIN JavaScript: un POST normal a la misma
# URI, y la pagina devuelve el resultado. Con fetch() obligatorio, el dia que el
# movil no ejecute JS no se puede apuntar nada.
grep -q "action='/api/apunte/manual'" "$AP" \
    && ok "el formulario es un POST normal a la misma URI (sin JavaScript obligatorio)" \
    || mal "el formulario no apunta al POST del apunte: el boton no haria nada"
grep -q "<input type='datetime-local'" "$AP" \
    && ok "la fecha se pide con el selector del movil (y se puede teclear a mano)" \
    || mal "la pagina no tiene campo de fecha"
# Los dos sitios: CSV (lo que lee Gastos y el analizador del PC) y NVS (lo que
# enseña el historico y lo que viaja en historicos.json).
grep -q 'csv_por_tipo(VEHICULO_DIR' main/portal/config_server_viaje.c \
    && ok "escribe el CSV con csv_por_tipo() (la misma cabecera que el apunte de la cabina)" \
    || mal "el apunte a mano no usa csv_por_tipo(): su hoja no cuadraria con la de la cabina"
grep -q 'repostajes_apuntar(d->epoch' main/portal/config_server_viaje.c \
    && ok "el repostaje a mano se apunta tambien en la NVS" \
    || mal "el repostaje a mano NO llega a la NVS: no saldria en el historico de la pantalla"
grep -q 'bombonas_compra_apuntar(d->epoch' main/portal/config_server_viaje.c \
    && ok "la compra de bombona a mano se apunta tambien en la NVS" \
    || mal "la compra de bombona a mano NO llega a la NVS"
grep -q 'bombonas_cambio_poner(d->epoch)' main/portal/config_server_viaje.c \
    && ok "el cambio de bombona a mano se apunta con bombonas_cambio_poner()" \
    || mal "el cambio a mano no usa bombonas_cambio_poner(): se quedaria solo en el CSV"
grep -q 'cambios_csv_en(ruta_hoja' main/portal/config_server_viaje.c \
    && ok "el cambio a mano deja su fila en bombonas_cambios.csv (el diario de la tarjeta)" \
    || mal "el cambio a mano no escribe su CSV: no quedaria en la tarjeta"
# Y las lapidas: el apunte manual es una puerta de entrada mas, y un apunte
# borrado a mano no puede resucitar por ella (regla 20 para el resto de puertas).
grep -q 'historicos_borrados_esta(lapida' main/portal/config_server_viaje.c \
    && ok "el apunte a mano mira las lapidas (no resucita lo borrado a mano)" \
    || mal "el apunte a mano no mira las lapidas: un apunte borrado volveria por aqui"
# Y los enlaces: la pagina existe, pero hay que poder LLEGAR a ella.
grep -qF "PORTAL_HEAVY_BASE \"/api/apunte/manual" main/portal/charts_svg.c \
    && ok "/data enlaza la pagina del apunte a mano" \
    || mal "/data NO enlaza el apunte a mano: solo se llegaria escribiendo la URL entera"
grep -qF "PORTAL_HEAVY_BASE \"/api/apunte/manual" main/portal/config_server.c \
    && ok "el Dashboard enlaza la pagina del apunte a mano" \
    || mal "el Dashboard NO enlaza el apunte a mano"
# Y con PORTAL_HEAVY_BASE delante: un href relativo lo pediria al puerto 80, donde
# ese endpoint no existe (404 y a otra cosa). Ya paso con los .tar el 09-sep-2026.
if grep -q "href='/api/apunte/manual'" main/portal/charts_svg.c main/portal/config_server.c; then
    mal "hay un enlace al apunte a mano SIN PORTAL_HEAVY_BASE: lo pediria al puerto 80 (404)"
else
    ok "los enlaces al apunte a mano llevan el puerto del servidor pesado"
fi

echo "=== 23. El historial de bombonas se puede sacar en CSV ==="
# 11-dic-2026. Las dos mitades del historial (cambios en NVS, compras en el CSV
# de la tarjeta) solo se veian en la pantalla de la P4. El dueño pidio sacarlas
# en un fichero; el endpoint vive solo en main/portal/data_bombonas.c y se pierde
# sin ruido si alguien toca el registro, el cerrojo de la SD o la cabecera.
BD=main/portal/data_bombonas.c
grep -q 'handle_data_bombonas_csv' main/portal/data_bombonas.h \
    && ok "data_bombonas.h declara el handler" \
    || mal "data_bombonas.h no declara handle_data_bombonas_csv"
grep -q 'registrar(server_heavy, &uri_data_bombonas_csv)' main/portal/config_server.c \
    && ok "/data/bombonas.csv va en el servidor pesado (8081)" \
    || mal "/data/bombonas.csv no esta registrada en el servidor pesado"
grep -q 'REQUIRE_AUTH_PORTAL_O_ADMIN(req)' "$BD" \
    && ok "la descarga pide clave (la del portal o la de admin, como los .csv)" \
    || mal "la descarga del CSV de bombonas no pide clave"
# Las dos fuentes: si una deja de leerse, el CSV sale a medias y nadie lo nota
# (el fichero es correcto, solo le faltan la mitad de las filas).
grep -q 'bombonas_get(&b)' "$BD" \
    && ok "lee los cambios de la NVS" \
    || mal "no lee los cambios de la NVS: el CSV perderia las duraciones"
grep -q 'bombona_csv_fila(linea, &cab, &c)' "$BD" \
    && ok "lee las compras de la tarjeta con el parser probado en host" \
    || mal "no lee las compras con bombona_csv_fila(): el CSV perderia las compras"
# El cerrojo de la SD durante TODA la lectura (datalogger y 1-wire escriben ahi;
# un fopen suelto a mitad de una escritura deja la tabla de FATFS tocada).
grep -q 'sd_reader_abrir()' "$BD" && grep -q 'sd_reader_cerrar()' "$BD" \
    && ok "la lectura de la tarjeta se declara con sd_reader_abrir/cerrar" \
    || mal "la lectura del CSV no marca sd_reader_abrir/cerrar: 'Soltar tarjeta' la cortaria"
grep -q 'la tarjeta esta ocupada' "$BD" \
    && ok "si la SD esta ocupada se avisa (no se sirve un historial a medias)" \
    || mal "si la SD esta ocupada se sirve el CSV sin las compras, en silencio"
# La cabecera que la app y la hoja de calculo esperan. Si cambia el orden o un
# nombre, el fichero sigue bajando y es el que lo abre quien lo nota.
BE=main/data/bombonas_export.h
grep -qF 'fecha_hora,tipo,dias,cuantas,moneda,precio\n' "$BE" \
    && ok "la cabecera es fecha_hora,tipo,dias,cuantas,moneda,precio" \
    || mal "la cabecera del CSV de bombonas ya no es la que espera la app"
# La mezcla y el formato tienen que estar en el modulo PURO: si alguien vuelve a
# formatear dentro del handler, la prueba de host deja de cubrir lo que se sirve
# (el compilador no se queja de eso, y en la placa solo se ve abriendo el CSV).
grep -q 'bombonas_export_csv(&b, compras, nc' "$BD" \
    && ok "el handler delega la mezcla en el modulo puro" \
    || mal "el handler vuelve a mezclar a mano: la prueba de host ya no cubre el CSV"
if grep -q 'localtime_r\|snprintf(buf + pos' "$BD"; then
    mal "data_bombonas.c vuelve a formatear filas: eso va en bombonas_export.c (probado en host)"
else
    ok "el handler no formatea filas (solo lee la NVS y la tarjeta)"
fi
grep -q '/ 86400u' main/data/bombonas_export.c \
    && ok "los dias de un cambio salen de la resta con el cambio anterior" \
    || mal "no se calculan los dias de duracion de la bombona"
grep -q 'test_bombonas_export.c main/data/bombonas_export.c' test/run.sh \
    && ok "la prueba del CSV de bombonas sigue en test/run.sh" \
    || mal "falta la prueba de host del CSV de bombonas en test/run.sh"
# Y llegar a el: enlace en /data (bajar el fichero desde el navegador tambien).
grep -qF "PORTAL_HEAVY_BASE \"/data/bombonas.csv'" main/portal/charts_svg.c \
    && ok "/data enlaza bombonas.csv" \
    || mal "/data NO enlaza bombonas.csv: solo por la app"

# (Regla 20 ampliada el 11-dic-2026, cazado en placa): el borrado de un CAMBIO
# limpiaba la NVS y dejaba la lapida, pero su fila se quedaba en
# bombonas_cambios.csv de la tarjeta. La compra y el repostaje si la quitaban.
if awk '/bool bombonas_cambio_borrar\(/{f=1} f&&/cambio_csv_quitar_fila\(/{print;exit}' \
       main/data/bombonas.c | hay .; then
    ok "borrar un CAMBIO quita tambien su fila del CSV de la tarjeta"
else
    mal "borrar un CAMBIO no quita su fila de bombonas_cambios.csv: se queda en la tarjeta"
fi

echo "=== 24. Un .tmp se publica con fs_publicar_tmp (FatFs no pisa el destino) ==="
# 11-dic-2026, cazado con una prueba EN PLACA (no en host): el rename() de FatFs
# NO pisa el destino, al contrario que el de POSIX. El patron ".tmp + rename()"
# de toda la vida, por tanto, falla EN SILENCIO en cuanto el fichero bueno
# existe: historicos.json dejaba de actualizarse (y se reintentaba cada 5 s sin
# decir nada util) y las filas borradas del historico se quedaban en el CSV del
# vehiculo. El ayudante data/fs_publicar.c hace el baile .bak -> nuevo ->
# restaurar si falla. Aqui se vigila que los que publican un .tmp lo usen.
for f in main/data/repostajes.c main/data/bombonas.c main/data/historicos_sd.c; do
    if grep -q 'fs_publicar_tmp(' "$f"; then
        ok "$f publica su .tmp con fs_publicar_tmp()"
    else
        mal "$f NO usa fs_publicar_tmp(): un rename() a pelo falla si el destino existe"
    fi
    # Y que no quede un rename a pelo (fuera de comentarios): el fallo no se
    # nota hasta que el fichero bueno ya existe, o sea, el dia que mas importa.
    if grep -vE '^\s*(/\*|\*)' "$f" | hay 'rename\(' ; then
        mal "$f sigue llamando a rename() para publicar: usa fs_publicar_tmp()"
    else
        ok "$f no llama a rename() a pelo"
    fi
done
grep -q 'fs_publicar_tmp(HIST_RUTA_TMP, HIST_RUTA)' main/data/historicos_sd.c \
    && ok "historicos.json se publica con el ayudante (era el que mas fallaba)" \
    || mal "historicos.json y su .tmp no pasan por fs_publicar_tmp()"
grep -q 'fs_publicar_tmp(ruta_tmp, ruta)' main/portal/config_server_viaje.c \
    && ok "el cierre del viaje usa el mismo ayudante" \
    || mal "publicar_resumen() ya no usa fs_publicar_tmp()"
grep -q 'fat_rename' test/viaje_cierre_arnes.c \
    && ok "el arnes del cierre sigue simulando el rename de FatFs" \
    || mal "el arnes del cierre ya no simula el rename de FatFs: no probaria nada"
grep -q 'fs_publicar_tmp' main/data/fs_publicar.c \
    && ok "el ayudante fs_publicar_tmp() esta en data/fs_publicar.c" \
    || mal "falta fs_publicar_tmp() en data/fs_publicar.c"
grep -q 'test_fs_publicar.c main/data/fs_publicar.c' test/run.sh \
    && ok "la prueba de host del ayudante sigue en test/run.sh" \
    || mal "falta la prueba de host de fs_publicar.c en test/run.sh"

echo "=== 25. Un apunte a mano se guarda aunque la tarjeta falle ==="
# 11-dic-2026, cazado en placa: con la SD en error, apuntar un repostaje daba
# "la tarjeta no ha dejado escribir el apunte" y el apunte NO se guardaba en
# ningun sitio. La NVS es la fuente de verdad y no necesita tarjeta: el apunte
# tiene que entrar ahi SIEMPRE, y la tarjeta ser solo la copia que viaja.
CV=main/portal/config_server_viaje.c
grep -q 'define AVISO_SIN_TARJETA' "$CV" \
    && ok "el aviso de 'la tarjeta no lo ha cogido' esta definido" \
    || mal "no hay aviso para cuando la tarjeta no coge el apunte"
l_nvs=$(grep -n 'repostajes_apuntar(d->epoch' "$CV" | head -1 | cut -d: -f1)
l_csv=$(grep -n 'csv_por_tipo(VEHICULO_DIR, evento, jd, cuando)' "$CV" | head -1 | cut -d: -f1)
if [ -n "$l_nvs" ] && [ -n "$l_csv" ] && [ "$l_nvs" -lt "$l_csv" ]; then
    ok "la NVS se escribe ANTES que la tarjeta (linea $l_nvs < $l_csv)"
else
    mal "el apunte se sigue escribiendo primero en la tarjeta (NVS linea ${l_nvs:-?}, tarjeta ${l_csv:-?}): con la SD en error se perderia"
fi
grep -q 'repostajes_tiene(d->epoch)\|bombonas_compra_tiene(d->epoch)' "$CV" \
    && ok "se comprueba que el apunte entro de verdad en la NVS" \
    || mal "no se comprueba que el apunte este en la NVS: un fallo silencioso diria que si"
grep -q '\\"aviso\\":' main/portal/config_server_apunte.c \
    && ok "el portal devuelve 'aviso' en el 200 (la app lo puede enseñar)" \
    || mal "el portal no devuelve 'aviso': la app diria que todo fue bien"
grep -q 's_aviso\[0\]' main/ui/settings/apunte_form.c \
    && ok "la pantalla de la P4 avisa cuando la tarjeta no lo ha cogido" \
    || mal "la pantalla de la P4 no avisa del apunte guardado solo en la placa"

echo "=== 29. Todos los apuntes quedan en el archivo de la tarjeta ==="
# 11-dic-2026: con un viaje abierto el apunte se escribia SOLO en la carpeta de
# ese viaje, asi que /sdcard/vehiculo no tenia el historial completo y lo unico
# con "todo" era el anillo de la NVS (que se llena). Ahora todo apunte se copia
# tambien a vehiculo/apuntes.csv, sea del tipo que sea.
CV=main/portal/config_server_viaje.c
grep -q 'archivar_apunte(cuando, tipo, jd)' "$CV" \
    && ok "el apunte de la cabina se archiva en vehiculo/apuntes.csv" \
    || mal "el apunte de la cabina NO se archiva: con viaje abierto solo queda en su carpeta"
grep -q 'archivar_apunte(cuando, evento, jd)' "$CV" \
    && ok "el apunte a mano se archiva tambien" \
    || mal "el apunte a mano no se archiva"
grep -q 'archivo_idx_contiene' "$CV" \
    && grep -q 'archivo_idx_cargar' "$CV" \
    && ok "el archivo no repite un apunte con indice en RAM (sin tope de 64 KB)" \
    || mal "el archivo no comprueba si el apunte ya estaba: se duplicaria"
grep -q 'data/apunte_archivo.h' main/portal/config_server_viaje.c \
    && grep -q 'test_apunte_archivo.c main/data/apunte_archivo.c' test/run.sh \
    && ok "el modulo del archivo tiene su prueba de host en test/run.sh" \
    || mal "falta la prueba de host del archivo en test/run.sh"
# La tarea que escribe el JSON: con los anillos en la pila se quedo sin ella
# (stack protection fault, 11-dic-2026). 12 KB es el suelo.
grep -q 'xTaskCreate(tarea_hist_sd, "hist_sd", 12288' main/data/historicos_sd.c \
    && ok "la tarea del JSON tiene 12 KB de pila interna (construir_json lleva los anillos)" \
    || mal "la tarea del JSON vuelve a 8 KB o se ha movido a PSRAM: construir_json/SD necesitan pila interna"

echo "=== 28. Gastos y el CSV no pierden un apunte que solo esta en la NVS ==="
# 11-dic-2026: con la tarjeta caida el apunte a mano se guarda en la NVS pero no
# en el CSV. Gastos suma los CSV, asi que el importe desaparecia del total. Se
# suman los de la NVS que no esten ya en ningun CSV (por epoch).
GT=main/portal/config_server_gastos.c
grep -q 'visto_anotar' "$GT" \
    && grep -q 'DESCARTADO_PREFIJO' "$GT" \
    && ok "Gastos apunta los epochs de los CSV que suma (indice dinamico, sin DESCARTADO_)" \
    || mal "Gastos no apunta los epochs: podria contar dos veces lo de la NVS"
grep -q 'repostajes_copia(&rep)' "$GT" \
    && grep -q 'gastos_add_repostaje' "$GT" \
    && ok "Gastos suma los repostajes que solo estan en la NVS" \
    || mal "Gastos no suma los repostajes que solo estan en la NVS"
grep -q 'bombonas_compras_copia(&compras)' "$GT" \
    && grep -q 'gastos_add_bombona' "$GT" \
    && ok "Gastos suma las compras que solo estan en la NVS" \
    || mal "Gastos no suma las compras que solo estan en la NVS"
grep -q 'bombonas_compras_copia(&nvs)' main/portal/data_bombonas.c \
    && ok "/data/bombonas.csv incluye las compras de la NVS" \
    || mal "/data/bombonas.csv se deja las compras que solo estan en la NVS"
# Y que las dos copias sean de RAM (no pueden leer la SD con el cerrojo tomado).
grep -q 'void repostajes_copia' main/data/repostajes.c \
    && grep -q 'void bombonas_compras_copia' main/data/bombonas.c \
    && ok "las copias de la NVS son de RAM (no leen la tarjeta)" \
    || mal "faltan las copias de RAM (con el cerrojo de la SD tomado no se puede leer)"

echo "=== 27. No se baja de version por el aire (la radio va emparejada) ==="
# 11-dic-2026, arbitraje del proyecto en conjunto: el gesto "vuelvo al .bin de
# antes" deja la P4 MUDA, porque la radio lleva 3.1.0 y una radio 3.x no habla
# con un host 2.x. El OTA tiene que rechazar un firmware mas antiguo.
OU=main/portal/ota_update.c
grep -q 'version_comparar(nueva.version' "$OU" \
    && ok "el OTA compara la version del .bin con la que corre" \
    || mal "el OTA no compara versiones: se podria instalar un .bin mas antiguo"
grep -q '409 Conflict' "$OU" \
    && ok "un .bin mas antiguo se rechaza con 409 y su motivo" \
    || mal "un .bin mas antiguo no se rechaza (la placa se quedaria sin radio)"
grep -q 'MAS VIEJA que el host' main/main.c \
    && ok "si la radio es mas vieja que el host, se dice al arrancar" \
    || mal "no se avisa de una radio mas vieja que el host (el BLE no iria)"
grep -q 'no habla con un host 2.x\|no habla con un host 2' main/portal/ota_update.c \
    && ok "el mensaje del rechazo explica el motivo (radio 3.x / host 2.x)" \
    || mal "el rechazo no explica el motivo: el usuario no sabria por que"

echo "=== 26. El portal arranca UNA vez (no dos a la carrera) ==="
# 11-dic-2026, visto en el log de CADA arranque: config_server_start() la llaman
# main.c y la tarea del ciclo del AP casi a la vez; las dos montaban SPIFFS y
# las dos pedian el puerto 80, y la segunda se comia "error in listen (112)"
# (EADDRINUSE). El pestillo s_arrAncando deja que lo haga una sola.
CS=main/portal/config_server.c
grep -q 's_arrAncando' "$CS" \
    && ok "config_server_start() tiene el pestillo de 'uno a la vez'" \
    || mal "han quitado el pestillo de config_server_start(): volveria el doble arranque"
grep -q 'config_server_start_body' "$CS" \
    && ok "el cuerpo del arranque esta separado del envoltorio" \
    || mal "config_server_start() ya no delega en su cuerpo: revisa el pestillo"
# Y que no haya un httpd_start suelto por ahi fuera de las dos funciones que lo
# hacen a proposito (los dos servidores).
N=$(grep -c 'httpd_start(' "$CS")
if [ "$N" -eq 2 ]; then
    ok "solo hay dos httpd_start (ligero y pesado)"
else
    mal "hay $N httpd_start en config_server.c (se esperan 2: ligero y pesado)"
fi

echo "=== 30. La SD se toca con el cerrojo del bus (arbitraje del 12-dic-2026) ==="
# Las dos auditorias de la SD del 12-dic vieron sitios que leian o renombraban en
# la tarjeta SIN camera_sd_bus_lock(). Eran los peores: no fallan siempre, fallan
# el dia que el datalogger o la camara estan dentro. Esta seccion no es un
# analisis completo (eso pediria mirar cada acceso); fija los cuatro arreglos.
# 1) El respaldo .bak del historico: con cerrojo y UNA vez por arranque (el
#    camino del dedo no se queda esperando a la tarjeta por un stat que solo
#    hace falta tras un corte de corriente).
HI=main/data/historicos_sd.c
grep -q 'static void recuperar_bak' "$HI" \
    && grep -q 's_bak_mirado' "$HI" \
    && ok "el .bak del historico se mira una vez por arranque" \
    || mal "vuelve a mirarse el .bak en cada apunte (o se ha perdido el pestillo)"
awk '/static void recuperar_bak/,/^}/' "$HI" | hay 'camera_sd_bus_lock' \
    && ok "la recuperacion del .bak toma el cerrojo del bus" \
    || mal "la recuperacion del .bak renombra sin el cerrojo del bus"
# 2) Los .bak de bombonas y repostajes, en su init.
for F in main/data/bombonas.c main/data/repostajes.c; do
    FUN=$(grep -o 'void [a-z_]*_init(void)' "$F" | head -1 | awk '{print $2}' | cut -d'(' -f1)
    if awk "/^void ${FUN}/,/^}/" "$F" | hay 'camera_sd_bus_lock'; then
        ok "$F: ${FUN}() recupera el .bak con el cerrojo del bus"
    else
        mal "$F: ${FUN}() toca la SD sin el cerrojo del bus"
    fi
done
# 3) Los .real/.sim del simulador, que se deshacen en CADA arranque con el
#    datalogger ya vivo (el unlink del csv de hoy caia en mitad de un volcado).
SO=main/sim_overview.c
awk '/^void sim_overview_restaurar_reales/,/^}/' "$SO" | hay 'camera_sd_bus_lock' \
    && ok "sim_overview_restaurar_reales() toma el cerrojo del bus" \
    || mal "los .real/.sim se deshacen sin el cerrojo del bus"
# 4) El .tar de carpetas con subcarpetas: si falla el LISTADO, 503 y nada de
#    cierre de tar (antes salia un paquete valido al que le faltaban carpetas).
DT=main/portal/data_export_tar.c
awk '/static esp_err_t handle_tar_dir_of_subdirs/,/^}/' "$DT" | hay 'fallo_lista' \
    && ok "si no se puede listar la raiz, el .tar NO se manda a medias" \
    || mal "el .tar de subcarpetas se manda a medias si falla el listado"
# 5) El temporal del driver SD en RAM interna, a 4 KB y no 8 (el pool llego a
#    12 B libres y la SD fallo con "allocate_dma_buf ... (0x101)").
DL=components/datalogger/datalogger.c
grep -q 'unaligned_multi_block_rw_max_chunk_size = 8' "$DL" \
    && ok "el temporal DMA de la SD es de 4 KB (8 bloques)" \
    || mal "el temporal DMA de la SD vuelve a 8 KB (16 bloques)"
# 6) La radio en PSRAM: los ~37 KB fijos de staging/agregacion no salen del
#    mismo pool interno que usan la SD y la camara.
for KC in sdkconfig sdkconfig.defaults; do
    grep -q '^CONFIG_EH_HOST_PORT_DMA_PREFER_SPIRAM=y' "$KC" \
        && ok "$KC: la radio prefiere PSRAM para sus buffers DMA" \
        || mal "$KC: la radio vuelve a pedir sus buffers DMA a la RAM interna"
done
grep -q '^CONFIG_ESP_HOSTED_MEMPOOL_PREFER_SPIRAM=y' sdkconfig.defaults \
    && mal "sdkconfig.defaults vuelve a llevar el simbolo muerto ESP_HOSTED_MEMPOOL_PREFER_SPIRAM" \
    || ok "sdkconfig.defaults no lleva el simbolo muerto del mempool"

echo "=== 31. La pantalla no repinta lo que no cambia (arbitraje del 12-dic-2026) ==="
# El arbitraje midio ~22 refrescos/s con la pantalla quieta, casi todos de
# timers que escribian sin comparar. Estas comprobaciones fijan los arreglos
# para que no vuelvan:
# 1) El diagnostico SOBRA de Ajustes tambien al entrar por el MENU (antes solo
#    lo hacia el tour de capturas).
SP=main/ui/settings/settings_panel.c
grep -q 'static void settings_medir_sobra' "$SP" \
    && ok "Ajustes mide la pagina con una funcion propia" \
    || mal "ha desaparecido settings_medir_sobra(): el aviso SOBRA no se calcula"
awk '/static void settings_menu_page_changed_cb/,/^}/' "$SP" | hay 'settings_medir_diferido_armar' \
    && ok "el menu de Ajustes mide SOBRA al entrar (diferido, ya colocada)" \
    || mal "entrar por el menu ya no mide SOBRA: la promesa de la guia queda sin comprobar"
# 2) El aviso de OTA corre en la tarea de esp_timer: no puede quedarse 1,1 s
#    esperando al cerrojo de LVGL (se reintenta desde un lv_timer).
UI=main/ui.c
awk '/static void ota_seguro_cb/,/^}/' "$UI" | hay 'ota_overlay_borrar_ya' \
    && ok "el aviso de OTA no bloquea esp_timer (un intento y reintento en LVGL)" \
    || mal "ota_seguro_cb vuelve a bloquear la tarea de esp_timer"
# 3) Los indicadores de la barra escriben con guarda "solo si cambia".
for CB in ble_indicator_timer_cb sd_indicator_timer_cb gps_indicator_timer_cb; do
    awk "/static void $CB/,/^}/" "$UI" | hay '_si_cambia' \
        && ok "el indicador ${CB%%_timer_cb} escribe solo si cambia" \
        || mal "el indicador ${CB%%_timer_cb} repinta cada segundo sin comparar"
done

echo "=== 32. Los parches a terceros van en TODOS los caminos de compilacion ==="
# patches/LEEME.md promete que release.sh, la bateria, build_p4.sh y el CI
# aplican los tres aplicadores. Si se anade un camino nuevo (o se olvida uno),
# el firmware publicado y el que compila el CI podrian no ser el mismo. Esta
# regla nace del parche de esp_hosted del 12-dic-2026 (buffers de paquete en
# PSRAM): sin el, la radio se come la RAM interna DMA y la SD falla con 0x101.
for AP in aplicar_parche_idf aplicar_parche_esp_video aplicar_parche_esp_hosted; do
    grep -q "$AP" release.sh \
        && ok "release.sh aplica $AP" \
        || mal "release.sh NO aplica $AP: lo publicado no llevaria el arreglo"
    grep -q "$AP" .github/workflows/build.yml \
        && ok "el CI aplica $AP" \
        || mal "el CI NO aplica $AP: compilaria algo distinto de lo publicado"
    # Estas dos viven fuera del repo (herramientas de esta maquina): si estan,
    # se comprueban; en el CI no existen y no se puede pedir.
    for F in ../scripts/build_p4.sh ../scripts/verificar_todo.sh; do
        [ -f "$F" ] || continue
        grep -q "$AP" "$F" \
            && ok "$(basename "$F") aplica $AP" \
            || mal "$(basename "$F") NO aplica $AP: el build de ahi no seria el publicado"
    done
done
[ -x scripts/aplicar_parche_esp_hosted.sh ] \
    && [ -f patches/esp_hosted/0001-buffers-de-paquete-en-psram.patch ] \
    && ok "el parche de esp_hosted (buffers de paquete en PSRAM) esta y es ejecutable" \
    || mal "falta el parche de esp_hosted o su aplicador no es ejecutable"

echo "=== 33. Las paginas del portal se pueden decodificar (UTF-8 valido) ==="
# 12-dic-2026: UN nombre de carpeta de la tarjeta con un byte suelto (los nombres
# son bytes de FAT) hizo que /data/viajes dejara de decodificarse y la app no
# viera NINGUN viaje ("Unexpected extension byte at offset 6116"), ni los buenos.
# Las paginas que pintan nombres de la tarjeta los tienen que sanear antes.
grep -q 'data/texto_utf8.h' main/portal/config_server_viaje.c \
    && ok "la pagina de viajes incluye el saneador de UTF-8" \
    || mal "la pagina de viajes pinta nombres de la tarjeta sin sanear"
awk '/char nombre_esc\[256 \* 6\]/,/html_escape\(nombre_valido/' main/portal/config_server_viaje.c | hay 'texto_utf8_sanea' \
    && ok "los nombres de carpeta se sanean antes de html_escape" \
    || mal "los nombres de carpeta se pintan sin sanear (pagina no decodificable)"
grep -q 'test_texto_utf8' test/run.sh \
    && ok "el saneador tiene prueba de host en la bateria" \
    || mal "el saneador no esta en test/run.sh: podria romperse sin avisar"

echo "=== 34. El termostato del frigo se apunta y se cruza con el consumo ==="
# 13-dic-2026: el termostato del frigo es mecanico y sus 4 LEDs no llegan a la
# P4. El nivel se apunta a mano desde la app y se quiere cruzar con la
# temperatura del congelador y el gas. Lo que se fija:
#  - el CSV del frigo lleva la columna `termo` AL FINAL (los lectores por
#    indice no se enteran) y la fila tiene una conversion mas;
#  - el nivel se guarda en la NVS y solo admite 0..4;
#  - el portal lo sirve y lo acepta;
#  - la media por nivel tiene prueba de host en la bateria.
grep -q 'gas_hoy_g,termo' components/datalogger/datalogger.h \
    && ok "el CSV del frigo lleva la columna termo al final" \
    || mal "el CSV del frigo no lleva la columna termo"
grep -q '"%s,%s,%s,%s,%d,%d,%u,%\.1f,%d' components/datalogger/datalogger.h \
    && ok "la fila del CSV tiene la conversion del termo" \
    || mal "la fila del CSV no tiene la conversion del termo"
N=$(grep -c 'DATALOGGER_CSV_ROW,' components/datalogger/datalogger.c)
grep -q 'e->termo)' components/datalogger/datalogger.c && [ "$N" -ge 1 ] \
    && ok "las dos escrituras del CSV pasan el termo" \
    || mal "alguna escritura del CSV no pasa el termo"
grep -q 'nivel > FRIGO_TERMO_MAX' components/frigo/frigo.c \
    && ok "el nivel del termostato se valida (0..4) antes de guardarlo" \
    || mal "frigo_termo_set() no valida el nivel"
grep -q 'NVS_KEY_TERMO' components/frigo/frigo.c \
    && ok "el nivel del termostato se guarda en la NVS" \
    || mal "el nivel del termostato no se guarda en la NVS"
grep -q 'handle_api_frigo_termo' main/portal/config_server.c \
    && grep -q '/api/frigo/termo' main/portal/config_server.c \
    && ok "el portal sirve /api/frigo/termo" \
    || mal "el portal no sirve /api/frigo/termo"
grep -q 'dev=termo' main/portal/config_server.c \
    && ok "/control acepta dev=termo" \
    || mal "/control no acepta dev=termo (la app no podria apuntarlo)"
grep -q 'test_termo_media' test/run.sh \
    && ok "la media por nivel tiene prueba de host en la bateria" \
    || mal "la media por nivel no tiene prueba de host"

echo "=== 35. La card del frigo ensena el termostato apuntado (14-dic-2026) ==="
# Los 4 LEDs de la card frigo son un espejo de los del termostato de verdad: el
# nivel (0..4) lo apunta el dueno desde la app y la P4 lo pinta junto al
# ventilador, para compararlo con la nevera de un vistazo. Si alguien quita la
# columna o su refresco, la pantalla deja de ensenarlo sin que nada falle.
if grep -q "col_termo" main/ui/views/view_overview.c \
   && grep -q "frigo_termo_get" main/ui/views/view_overview.c \
   && grep -q "FRIGO_TERMO_MAX" main/ui/views/view_overview.c; then
    ok "la card frigo crea y refresca los 4 LEDs del nivel de termostato"
else
    mal "la card frigo no tiene los 4 LEDs del termostato (col_termo/frigo_termo_get)"
fi
# Y la grafica del frigo (la que se abre tocando la card): la serie "Termo" con
# el nivel de cada muestra y los botones 0..4 para cambiarlo desde ahi. Es lo
# que se pidio el 14-dic: mirar el registro y cambiar el nivel en el mismo sitio.
if grep -q "s_ser_termo" main/ui/history/frigo_history_screen.c \
   && grep -q "s_btn_termo" main/ui/history/frigo_history_screen.c \
   && grep -q "frigo_termo_set" main/ui/history/frigo_history_screen.c \
   && grep -q "e->termo" main/ui/history/frigo_history_screen.c; then
    ok "la grafica del frigo pinta la serie Termo y tiene el selector 0..4"
else
    mal "la grafica del frigo no tiene la serie/selector del termostato"
fi
# El parser de la linea vive en data/frigo_csv.c (C puro) para poder probarlo
# en el PC: log_browser se limita a abrir el fichero y llamarlo.
if grep -q "frigo_csv_linea" main/log_browser.c \
   && grep -q "out->termo" main/data/frigo_csv.c; then
    ok "el lector del CSV del frigo usa el parser puro (lee la columna termo)"
else
    mal "log_browser no usa data/frigo_csv.c o el parser no lee la columna termo"
fi
if grep -q "test_frigo_csv" test/run.sh; then
    ok "el parser del CSV del frigo tiene prueba de host"
else
    mal "el parser del CSV del frigo se ha quedado sin prueba de host"
fi

echo "=== 36. La copia de configuracion lleva los secretos (y respeta la vista) (14-dic-2026) ==="
# La placa del banco perdio la NVS entera el 14-dic-2026 (el .bin -full a 0x0
# borra la NVS) y con ella las 3 claves AES de Victron: la copia de la SD no
# las llevaba. Ahora van en un bloque "secrets" cifrado con AES-256-GCM
# (data/backup_secretos.c; clave derivada de la MAC, sin nada que recordar).
CB=main/config_backup.c
BS=main/data/backup_secretos.c
if grep -q 'backup_secretos_cifrar' "$CB" && grep -q 'cJSON_AddItemToObject(root, "secrets"' "$CB"; then
    ok "el export guarda los secretos de la copia en un bloque cifrado"
else
    mal "el export de la copia ya no guarda los secretos cifrados (claves AES/Wi-Fi/admin)"
fi
if grep -q 'backup_secretos_descifrar' "$CB" && grep -q 'cJSON_GetObjectItem(root, "secrets")' "$CB"; then
    ok "el import descifra los secretos de la copia"
else
    mal "el import no descifra el bloque de secretos de la copia"
fi
if grep -q '"wifi_pass"' "$CB" && grep -q '"admin_pass"' "$CB" && grep -q 'hex_encode(devs\[i\].aes_key' "$CB"; then
    ok "la copia mete en los secretos la clave del Wi-Fi, la de administracion y las AES"
else
    mal "a la copia le falta alguna clave (Wi-Fi, administracion o AES de Victron)"
fi
if grep -q 'mbedtls_gcm_crypt_and_tag' "$BS" && grep -q 'mbedtls_gcm_auth_decrypt' "$BS" \
   && grep -q 'BK_NONCE_LEN' "$BS"; then
    ok "el cifrado de los secretos es AES-GCM (mbedtls), con nonce y etiqueta"
else
    mal "backup_secretos.c no cifra con AES-GCM"
fi
if grep -q 'claves Wi-Fi, admin y AES' main/ui/settings/settings_panel.c; then
    ok "la pantalla avisa de que la copia lleva las claves"
else
    mal "la pantalla de Tarjeta SD no avisa de que la copia lleva claves"
fi
# view_mode del import: 0..6 (UI_VIEW_MODE_COUNT-1). Con 0..1 el Overview (6)
# se convertia en vista de bateria al importar (visto por el dueno 14-dic-2026).
if grep -q 'campo_rango(disp, "view_mode", 0, 6, 6)' "$CB"; then
    ok "el import de view_mode admite 0..6 y deja Overview (6) por defecto"
else
    mal "el import de view_mode ha vuelto a limitar a 0..1 (Overview -> bateria)"
fi
if grep -q '\*mode_out = 6;' components/config_storage/config_storage.c; then
    ok "sin ajuste guardado, la vista por defecto es Overview (6)"
else
    mal "sin ajuste guardado, la vista por defecto ya no es Overview"
fi
# POST /save: nombre opcional de la app (name=), con tope de 31 bytes.
CS=main/portal/config_server.c
if grep -q 'strstr(body, "name=")' "$CS" && grep -q 'name too long (max 31 bytes)' "$CS" \
   && grep -q 'device_name, sizeof devs\[i\].device_name, "%s", nombre' "$CS"; then
    ok "/save acepta el nombre opcional (name=) con tope de 31 bytes"
else
    mal "/save ya no guarda el nombre opcional que manda la app"
fi

echo "=== 37. /settime usa epoch de 64 bits (14-dic-2026) ==="
# long son 32 bits en la P4: TS_MAX = 4102444800L (2100-01-01) se desbordaba a
# negativo y /settime rechazaba TODAS las horas desde la auditoria del 29-nov;
# devolvia OK igualmente, asi que la app y el portal no se enteraban. El reloj
# solo lo ponia el GPS y la P4 de reserva (sin GPS) se quedo 1 h atrasada tras
# el borrado de la NVS. Con long long/LL el tope de 2100 funciona.
if awk '/static esp_err_t handle_settime/,/^}/' "$CS" | hay 'long long ts = 0' \
   && awk '/static esp_err_t handle_settime/,/^}/' "$CS" | hay 'ts = strtoll(val, NULL, 10)' \
   && awk '/static esp_err_t handle_settime/,/^}/' "$CS" | hay 'sscanf(p, "timestamp=%lld", &ts)' \
   && awk '/static esp_err_t handle_settime/,/^}/' "$CS" | hay 'TS_MAX = 4102444800LL' \
   && ! awk '/static esp_err_t handle_settime/,/^}/' "$CS" | hay '4102444800L;'; then
    ok "/settime lee y valida el epoch como 64 bits (entre 2001 y 2100)"
else
    mal "/settime vuelve a usar long de 32 bits: rechaza todas las horas en silencio"
fi

echo "=== 38. Memoria, SD y LVGL: el pase del 14-dic-2026 ==="
# Lo que se movio a PSRAM, lo que se dimensiono y el orden de cerrojos que se
# arreglo en el pase que salio de las auditorias de memoria (10-dic), SD
# (12-dic) y LVGL (12-dic). Si alguien lo deshace sin querer, la bateria lo dice.
grep -q 'static EXT_RAM_BSS_ATTR bh_flush_slot_t s_flush_snapshot' components/battery_history/battery_history.c \
    && ok "el snapshot de battery_history (14,3 KB) vive en PSRAM" \
    || mal "s_flush_snapshot ha vuelto a la RAM interna (14,3 KB)"
grep -q 'static EXT_RAM_BSS_ATTR char html\[6144\]' main/portal/config_server_apunte.c \
    && ok "el html del apunte (6 KB) vive en PSRAM" \
    || mal "el html del apunte ha vuelto a la RAM interna"
grep -q 'xTaskCreateWithCaps(bh_loader_task, "bh_loader", 5120' main/ui/history/battery_history_screen.c \
    && grep -q 'xTaskCreateWithCaps(frigo_loader_task, "frigo_loader", 5120' main/ui/history/frigo_history_screen.c \
    && ! grep -q 'xTaskCreateWithCaps(tarea_hist_sd' main/data/historicos_sd.c \
    && ok "los 2 loaders solo-SD tienen la pila en PSRAM (10 KB menos de interna); hist_sd sigue en interna" \
    || mal "los loaders han vuelto a pedir PSRAM (o hist_sd se ha movido a PSRAM con NVS dentro)"
grep -q 'cfg_heavy.stack_size = 16384;' main/portal/config_server.c \
    && ok "el httpd pesado tiene 16 KB de pila (antes 20 KB)" \
    || mal "el httpd pesado ha perdido su pila de 16 KB"
grep -q '#define DATALOGGER_MAX_ENTRIES  288' components/datalogger/datalogger.h \
    && ok "el anillo del datalogger guarda 24 h (288 entradas)" \
    || mal "el anillo del datalogger ha vuelto a 200 (16 h 40 min)"
grep -q 'const size_t cap = 96 \* 1024;' main/portal/config_server_gastos.c \
    && grep -q 'datalogger_sd_estado()' main/portal/config_server_gastos.c \
    && ok "/api/gastos cabe 240 meses y no da 200 sin tarjeta" \
    || mal "/api/gastos vuelve a 32 KB o a dar 200 con la tarjeta caida"
grep -q 'char linea\[512\];' main/data/bombonas.c \
    && ok "compras_de_csv lee lineas de 512 B (no parte las largas)" \
    || mal "compras_de_csv ha vuelto a linea[256]"
grep -q 'static char s_auth_header\[128\]' main/portal/config_server_auth.c \
    && ok "las cabeceras Basic tienen 128 B de margen" \
    || mal "s_auth_header ha vuelto a 96 B (95/96 con 32+32)"
grep -q 'remaining > 8192 ? 8192 : remaining' main/portal/data_export_tar.c \
    && ok "el .tar lee en trozos de 8 KB" \
    || mal "el .tar ha vuelto a trozos de 2 KB"
grep -q 'CAM_MAX_PIXELES' components/camera/camera.c \
    && grep -q 'JPEG_W \* JPEG_H \* 2' components/camera/camera.c \
    && ok "la camara limita los pixeles del JPEG y da margen a la salida" \
    || mal "la camara vuelve a aceptar 4096x4096 o a quedarse sin margen de JPEG"
grep -q 'PPA_SRM_COLOR_MODE_RGB565' components/camera/camera.c \
    && grep -q 'JPEG_ENCODE_IN_FORMAT_RGB565' components/camera/camera.c \
    && grep -q 'THUMB_SZ (((uint32_t)THUMB_W \* THUMB_H \* 2' components/camera/camera.c \
    && ok "camara: PPA y JPEG en RGB565 (sin expansion a RGB888)" \
    || mal "la camara ha vuelto a expandir las miniaturas a RGB888"
grep -q 'ns.free_entries < 126' main/portal/config_server_viaje.c \
    && ok "la NVS avisa con 126 entradas libres (antes 40)" \
    || mal "la NVS ha vuelto a avisar a 40 entradas libres"
grep -q '#define PERF_MAX_TAREAS 48' main/perf.c \
    && grep -q 'static char buf\[4096\];' main/portal/config_server.c \
    && ok "/api/perf cabe 48 tareas y el JSON no se corta (4096 B)" \
    || mal "/api/perf vuelve a perder la lista de tareas con los historicos abiertos"
if awk '/^void ui_on_panel_data/,/^}/' main/ui.c \
   | awk '/ble_ingest_feed_history\(d\)/{b=NR} /lvgl_port_lock\(100\)/{l=NR} END{exit !(b>0 && l>0 && b<l)}'; then
    ok "BLE apunta el historico ANTES de coger el cerrojo de LVGL (sin inversion con SD)"
else
    mal "BLE vuelve a coger el cerrojo de LVGL antes del historico (inversion con SD)"
fi
grep -q 'compras_nvs_t nuevo = s_compras;' main/data/bombonas.c \
    && grep -q 'if (guardar_compras_locked(&nuevo) == ESP_OK)' main/data/bombonas.c \
    && ok "borrar bombonas guarda en copia y solo adopta si la NVS acepta" \
    || mal "borrar bombonas vuelve a mutar la RAM antes de saber si la NVS acepto"
grep -q 'repostajes_t nuevo = s;' main/data/repostajes.c \
    && grep -q 'if (guardar_locked(&nuevo) == ESP_OK)' main/data/repostajes.c \
    && ok "borrar repostajes guarda en copia y solo adopta si la NVS acepta" \
    || mal "borrar repostajes vuelve a mutar la RAM antes de saber si la NVS acepto"
grep -q '"buffer de dibujo LVGL' main/esp_bsp.c \
    && ok "el arranque canta donde cae el buffer de dibujo de LVGL" \
    || mal "el buffer de dibujo de LVGL ha vuelto a no decir donde vive"

echo "=== 39. La SD fuera de la tarea de LVGL y sin lecturas cortas mudas (14-dic-2026) ==="
# #8 y #11 de la auditoria SD del 12-dic: lo que hacia E/S de SD en callbacks de
# LVGL se paso a tareas (borrados, backup, soltar tarjeta, reinicio) y las
# lecturas que se quedan cortas ya no se sirven como buenas.
if awk '/^static void borrar_modal_cb/,/^}/' main/ui/settings/bombona_historial.c \
   | hay 's_borrar_pend = true' \
   && ! awk '/^static void borrar_modal_cb/,/^}/' main/ui/settings/bombona_historial.c \
   | hay 'bombonas_compra_borrar(' \
   && awk '/^static void hist_task/,/^}/' main/ui/settings/bombona_historial.c \
   | hay 'bombonas_cambio_borrar(ep)'; then
    ok "borrar bombonas se ejecuta en hist_task, no en el callback de LVGL"
else
    mal "borrar bombonas vuelve a hacer NVS/SD en el callback de LVGL"
fi
if awk '/^static void borrar_modal_cb/,/^}/' main/ui/settings/repostaje_historial.c \
   | hay 's_borrar_pend = true' \
   && ! awk '/^static void borrar_modal_cb/,/^}/' main/ui/settings/repostaje_historial.c \
   | hay 'repostajes_borrar(' \
   && awk '/^static void hist_task/,/^}/' main/ui/settings/repostaje_historial.c \
   | hay 'repostajes_borrar(ep)'; then
    ok "borrar repostajes se ejecuta en hist_task, no en el callback de LVGL"
else
    mal "borrar repostajes vuelve a hacer NVS/SD en el callback de LVGL"
fi
awk '/^static void backup_tarea/,/^}/' main/ui/settings/settings_panel.c \
    | hay 'config_backup_export' \
    && awk '/^static void backup_lanzar/,/^}/' main/ui/settings/settings_panel.c \
    | hay 'xTaskCreate(backup_tarea' \
    && ! awk '/^static void backup_lanzar/,/^}/' main/ui/settings/settings_panel.c \
    | hay 'config_backup_export' \
    && ok "exportar/importar configuracion corre en la tarea bak_sd" \
    || mal "exportar/importar configuracion vuelve a hacer SD/NVS en LVGL"
grep -q 'xTaskCreate(soltar_tarjeta_tarea' main/ui/settings/trip_manager.c \
    && ! awk '/^static void do_soltar_tarjeta_action/,/^}/' main/ui/settings/trip_manager.c \
    | hay 'battery_history_flush' \
    && ok "soltar tarjeta vuelca y desmonta en soltar_sd, no en LVGL" \
    || mal "soltar tarjeta vuelve a hacer los flush en LVGL"
grep -q 'xTaskCreate(reboot_tarea' main/ui/settings/settings_about.c \
    && ! awk '/^static void do_reboot_action/,/^}/' main/ui/settings/settings_about.c \
    | hay 'ui_flush_all_before_restart' \
    && ! awk '/^static void reboot_tarea/,/^}/' main/ui/settings/settings_about.c \
    | hay 'lv_' \
    && ok "el boton Reiniciar vuelca en la tarea reboot (sin LVGL), no en el callback" \
    || mal "el boton Reiniciar vuelve a volcar en LVGL"
NERR=$(grep -c 'if (!csv && err_io)' main/portal/charts_svg.c || true)
grep -q 'if (n != (size_t)st.st_size) ok = false;' main/portal/charts_svg.c \
    && [ "${NERR:-0}" -ge 3 ] \
    && ok "charts_svg distingue fichero ausente de lectura corta (500 en CSV)" \
    || mal "charts_svg vuelve a servir un CSV truncado como bueno"
grep -q 'bool io_err = (ferror(f) != 0);' main/portal/data_bombonas.c \
    && grep -q 'return -1;' main/portal/data_bombonas.c \
    && ok "data_bombonas devuelve error si fgets/cierre fallan" \
    || mal "data_bombonas vuelve a devolver un historial parcial como bueno"
grep -q 'bool ok = true;' main/portal/config_server_vigilancia.c \
    && grep -q 'if (!ok) {' main/portal/config_server_vigilancia.c \
    && ok "vigilancia corta la respuesta JPEG si la lectura falla a mitad" \
    || mal "vigilancia vuelve a cerrar el chunked como si la foto estuviera entera"
grep -q 'static bool sumar_carpeta' main/portal/config_server_gastos.c \
    && grep -q 'if (!sd_ok)' main/portal/config_server_gastos.c \
    && ok "/api/gastos contesta 500 si alguna lectura de la SD se corta" \
    || mal "/api/gastos vuelve a dar 200 con un total parcial"
grep -q 'bool \*error' main/log_browser.h \
    && grep -q 'log_browser_load_battery(path, s_bh_buf, BH_LOG_MAX_ENTRIES, n,' main/ui/history/battery_history_screen.c \
    && grep -q 'log_browser_load_frigo(path, s_frigo_buf, FRIGO_LOG_MAX_ENTRIES,' main/ui/history/frigo_history_screen.c \
    && grep -q '(parcial)' main/ui/history/battery_history_screen.c \
    && grep -q '(parcial)' main/ui/history/frigo_history_screen.c \
    && ok "log_browser marca lecturas cortas por llamada y los historicos lo enseñan" \
    || mal "log_browser vuelve a tratar una lectura corta como un dia completo"


echo "=== 40. Dos revisiones de hardware (17-dic-2026) ==="
# El dueño lo dijo asi: "ten en cuenta de aqui en adelante que hay dos
# revisiones de hardware". La antigua (P4 rev<3.0 + panel original) usa
# sdkconfig; la nueva (P4 rev3.x + panel V2) usa sdkconfig.rev3_v2. Las dos se
# compilan en release.sh y grabar.sh elige con --rev3v2/--antigua. Si alguien
# quita la variante o vuelve a dejar el PHY/Fuente del panel en el valor que
# aborta en rev3, esto se pone rojo.
[ -f sdkconfig.rev3_v2 ]     && ok "existe sdkconfig.rev3_v2 (placa nueva)"     || mal "falta sdkconfig.rev3_v2: la placa rev3.2 + panel V2 se queda sin config"
grep -q '^CONFIG_JOINT_PANEL_LCD_V2=y$' sdkconfig.rev3_v2     && ok "sdkconfig.rev3_v2 activa el panel V2"     || mal "sdkconfig.rev3_v2 no activa CONFIG_JOINT_PANEL_LCD_V2"
grep -q '^# CONFIG_ESP32P4_SELECTS_REV_LESS_V3 is not set$' sdkconfig.rev3_v2     && grep -q '^CONFIG_ESP32P4_REV_MIN_301=y$' sdkconfig.rev3_v2     && ok "sdkconfig.rev3_v2 apunta a P4 rev>=3.0"     || mal "sdkconfig.rev3_v2 no apunta a P4 rev>=3.0 (REV_MIN_301)"
grep -q '^CONFIG_ESP_HOSTED_HOST_SDIO_CLK_KHZ=10000$' sdkconfig.rev3_v2     && ok "sdkconfig.rev3_v2 baja el SDIO de la C6 a 10 MHz (sin rayas en V2)"     || mal "sdkconfig.rev3_v2 no baja el SDIO de la C6 a 10 MHz"
grep -q '^CONFIG_SPIRAM_SPEED_250M=y$' sdkconfig.rev3_v2     && grep -q '^CONFIG_SPIRAM_SPEED_200M=y$' sdkconfig     && ok "PSRAM a 250 MHz en rev3v2 y a 200 MHz en la antigua"     || mal "la config de PSRAM por revision de hardware ha cambiado (rev3v2=250, antigua=200)"
for KC in sdkconfig sdkconfig.defaults sdkconfig.rev3_v2; do
    grep -q '^CONFIG_EH_HOST_PORT_DMA_PREFER_SPIRAM=y$' "$KC"         && ok "$KC: la radio prefiere PSRAM para sus buffers DMA"         || mal "$KC: la radio vuelve a pedir sus buffers DMA a la RAM interna"
done
grep -q 'build_rev3_v2' release.sh \
    && grep -q 'sdkconfig.rev3_v2' release.sh \
    && ok "release.sh compila las dos variantes" \
    || mal "release.sh no compila la variante rev3v2"
grep -q -- '--rev3v2' scripts/grabar.sh     && grep -q 'CHIP_REV' scripts/grabar.sh     && ok "grabar.sh distingue las dos variantes y comprueba la revision del chip"     || mal "grabar.sh no distingue las dos variantes"
grep -q 'sdkconfig.rev3_v2' README.md     && grep -q 'rev3.2' README.md     && ok "README documenta la placa rev3.2 + panel V2"     || mal "README no documenta la placa rev3.2 + panel V2"
grep -q 'sdkconfig.rev3_v2' CLAUDE.md     && ok "CLAUDE.md recuerda las dos revisiones de hardware"     || mal "CLAUDE.md no recuerda las dos revisiones de hardware"

echo "=== 41. Galeria de vigilancia: sesiones mas recientes primero (18-dic-2026) ==="
grep -q 'static int cmp_names_desc' main/ui/vigilancia/gallery.c     && grep -q 'subdirs ? cmp_names_desc : cmp_names' main/ui/vigilancia/gallery.c     && ok "las carpetas de sesion se ordenan de la mas reciente a la mas antigua"     || mal "la galeria vuelve a ordenar las sesiones de la mas antigua a la mas reciente"

echo "=== 42. Actualizador del C6 tambien para la placa nueva ==="
grep -q 'CONFIG_REL' tools/c6_updater/aplicar.sh     && grep -q 'sdkconfig.rev3_v2' tools/c6_updater/LEEME.md     && ok "el transportador del C6 tiene variante rev3v2 documentada"     || mal "el transportador del C6 no sirve para la placa nueva"

echo "=== 43. NE185: las tramas del selftest pasan su checksum (19-dic-2026) ==="
# El caso SHORE se anadio el 22-jun con el checksum viejo (no incluia b16);
# al cambiarlo el 24-jun a suma(b5..b18), su b19=0x00 dejo de cuadrar y cada
# arranque registraba "SELFTEST [FAIL chk] ... SHORE 230V ON" (4/5). Esta regla
# recalcula el checksum de las cinco tramas tal como las lee checksum_ok().
if python3 - main/ne185/ne185.c >/dev/null 2>&1 <<'PY'
import re, sys
src = open(sys.argv[1], encoding='utf-8').read()
m = re.search(r'static void ne185_self_test\(void\).*?\n    int n =', src, re.S)
assert m, 'selftest no encontrado'
frames = re.findall(r'\{\s*((?:0x[0-9A-Fa-f]{2}\s*,\s*){19}0x[0-9A-Fa-f]{2})\s*\}', m.group(0))
assert len(frames) == 5, f'frames={len(frames)}'
for i, f in enumerate(frames):
    b = [int(x.strip(), 16) for x in f.split(',')]
    assert len(b) == 20 and b[6] == 0x02, (i, b)
    assert sum(b[5:19]) & 0xff == b[19], (i, hex(sum(b[5:19]) & 0xff), hex(b[19]))
PY
then
    ok "las 5 tramas del selftest del NE185 cuadran con checksum_ok()"
else
    mal "alguna trama del selftest del NE185 no pasa el checksum (falso FAIL chk en cada arranque)"
fi

echo "=== 44. Guardado de logs: recrea la carpeta del dia antes de fopen (19-dic-2026) ==="
# rotate_files() borra las carpetas de dia vacias justo despues de encolar el
# autosave; si la task no gana el cerrojo, la del dia recien creado desaparece
# y el fopen falla. Se reproducia en los logs del 14, 16 y 17-dic (primer
# arranque del dia): "LOGSAVE: autosave OK" seguido de "fopen ... fallo".
if [ "$(awk '/^static void log_save_task\(void \*arg\)/,/^}/' main/log_capture/log_capture.c \
        | grep -c 'ensure_log_daydir(dir)')" -gt 0 ]; then
    ok "log_save_task recrea la carpeta del dia antes de abrir el fichero"
else
    mal "log_save_task no recrea la carpeta del dia tras la rotacion: se puede perder el log del primer arranque del dia"
fi

echo "=== 45. release.sh no publica una variante con el sello sucio (19-dic-2026) ==="
# La v5.98 rev3v2 se publico con JB_BUILD_DIRTY 1: el primer build reescribio
# sdkconfig y la segunda variante se configuro con el arbol sucio. release.sh
# restaura la config entre las dos y aborta si alguna cabecera dice DIRTY != 0.
if grep -q 'JB_BUILD_DIRTY  0' release.sh \
   && [ "$(grep -c '^restaurar_config$' release.sh)" -ge 2 ]; then
    ok "release.sh restaura la config entre variantes y exige JB_BUILD_DIRTY 0"
else
    mal "release.sh puede volver a publicar una variante con 'sin commitear' (restaura config / exige JB_BUILD_DIRTY 0)"
fi

echo "=== 46. Fallos de SD persistentes en NVS (20-dic-2026) ==="
# El triangulo rojo de la SD se pierde al cortar la bateria, y con la SD
# fallando el log no se puede guardar en ella. sd_diag anota en NVS la causa,
# hora, contadores y ultimas lineas W/E; se ve en el siguiente arranque y en
# Ajustes -> Tarjeta SD. Esta regla evita que desaparezca el enganche.
if [ -f main/sd_diag.c ] && [ -f main/sd_diag.h ] \
   && grep -q 'nvs_set_blob' main/sd_diag.c \
   && grep -q 'nvs_get_blob' main/sd_diag.c \
   && grep -q 'sd_diag_init()' main/main.c \
   && grep -q 'sd_diag_observar(' main/ui.c \
   && grep -q 'datalogger_sd_init_done' main/sd_diag.c \
   && grep -q 'datalogger_sd_init_done' components/datalogger/datalogger.h \
   && grep -q 'log_capture_ultimos_errores(' main/log_capture/log_capture.c \
   && grep -q 'sd_diag_resumen(' main/ui/settings/settings_panel.c; then
    ok "el ultimo fallo de SD se guarda en NVS, se lee al arrancar y se enseña en Tarjeta SD"
else
    mal "falta el registro NVS del fallo de SD o alguno de sus enganches (sd_diag/log_capture/ui/main)"
fi

echo "=== 47. Auditoria SD v6.0 (20-dic-2026): concurrencia e integridad ==="
# Reglas pedidas por el arbitraje de la auditoria independiente. Cada una
# fija un arreglo que no debe desaparecer.
if grep -q 's_flush_mutex' main/ne185_vlog.c && grep -q 'flush_to_sd_locked' main/ne185_vlog.c; then
    ok "C2: los volcados del NE185 se serializan con mutex"
else
    mal "C2: ne185_vlog.c vuelve a permitir dos volcados concurrentes"
fi
if grep -q 'pantalla_cerrar_lector' main/portal/ota_pantalla.c \
   && grep -q 'sd_reader_abrir' main/portal/ota_pantalla.c; then
    ok "C1: la pantalla OTA registra sus lectores y cierra con cerrojo"
else
    mal "C1: ota_pantalla.c vuelve a abrir/cerrar lectores fuera del cerrojo"
fi
if grep -q 'ota_reboot_tarea' main/portal/ota_update.c \
   && grep -q 'ui_flush_all_before_restart' main/portal/ota_update.c \
   && grep -q 'log_capture_esperar_guardado' main/portal/ota_update.c; then
    ok "C3: el reinicio de la OTA corre en tarea con pila y espera volcados"
else
    mal "C3: el reinicio de la OTA vuelve a hacer E/S en esp_timer o no espera el log"
fi
if grep -q 'ferror(in)' main/data/repostajes.c && grep -q 'ferror(in)' main/data/bombonas.c; then
    ok "I2: los borrados de CSV comprueban ferror antes de publicar"
else
    mal "I2: un borrado de CSV puede publicar un fichero truncado"
fi
if grep -q 'log_save_task' main/log_capture/log_capture.c \
   && grep -q '6144' main/log_capture/log_capture.c \
   && grep -q 'log_capture_save_task_handle' main/stack_watch.c; then
    ok "I11: log_save tiene pila de 6144 y esta en stack_watch"
else
    mal "I11: log_save vuelve a 4 KB o desaparece de stack_watch"
fi
if grep -q 'sd_quiesce(true)' main/ui/settings/trip_manager.c \
   && grep -q 'sd_quiesciendo' components/datalogger/datalogger.c \
   && grep -q 'sd_quiesciendo' components/battery_history/battery_history.c \
   && grep -q 'sd_quiesciendo' main/ne185_vlog.c \
   && grep -q 'sd_quiesciendo' main/data/solar_daily.c; then
    ok "C5 residual: soltar tarjeta para el muestreo y los volcados finales lo respetan"
else
    mal "C5 residual: pueden entrar muestras entre el volcado y el desmontaje"
fi
if grep -q 'DIR \*sd_opendir' components/camera/camera.c \
   && grep -q 'int sd_closedir' components/camera/camera.c \
   && for f in components/log_cleanup/log_cleanup.c main/log_capture/log_capture.c \
        main/ui/vigilancia/gallery.c main/portal/data_export_tar.c \
        main/portal/config_server_vigilancia.c main/portal/config_server_viaje.c; do
        grep -q 'sd_opendir' "$f" && grep -q 'sd_closedir' "$f" || exit 1
    done; then
    ok "C6: los DIR* de SD se registran como lectores y se cierran contando"
else
    mal "C6: hay un barrido de SD que no cuenta el DIR como lector"
fi
if grep -q 'archivo_idx_cargar' main/portal/config_server_viaje.c \
   && grep -q 'archivo_idx_contiene' main/portal/config_server_viaje.c \
   && ! grep -q 'ARCHIVO_LEER_MAX' main/portal/config_server_viaje.c; then
    ok "I3: el archivo de apuntes usa indice en RAM sin tope de 64 KB"
else
    mal "I3: archivar_apunte vuelve a releer el archivo o a dejar de deduplicar"
fi
if grep -q 'visto_anotar' main/portal/config_server_gastos.c \
   && grep -q 'DESCARTADO_PREFIJO' main/portal/config_server_gastos.c \
   && ! grep -q 'GASTOS_MAX_EPOCHS' main/portal/config_server_gastos.c; then
    ok "I6: /api/gastos usa epochs dinamicos y excluye los viajes descartados"
else
    mal "I6: /api/gastos vuelve a duplicar epochs o a contar DESCARTADO_"
fi
if grep -q 'if (fallo)' main/portal/data_export_tar.c \
   && grep -q 'if (omitir)' main/portal/data_export_tar.c; then
    ok "D1: un error de stat/fopen de una captura aborta el .tar sin cierre valido"
else
    mal "D1: data_export_tar.c puede cerrar un .tar valido al que le falta una captura"
fi
if grep -q 'divisores por slot' test/auditar.sh \
   && grep -q 'divisores por slot' components/datalogger/datalogger.c; then
    ok "C9: comentario y regla ya no afirman que el divisor de reloj se comparte con el C6"
else
    mal "C9: sigue el comentario obsoleto del divisor de reloj compartido"
fi
if grep -q 'readdir de %s fallo' main/ui/vigilancia/gallery.c \
   && grep -q 'readdir de %s fallo' main/portal/config_server_vigilancia.c \
   && grep -q 'readdir de %s fallo' components/log_cleanup/log_cleanup.c; then
    ok "I10: los barridos de galeria/vigilancia/logs comprueban errno tras readdir"
else
    mal "I10: un readdir con error de SD puede parecer un final normal"
fi

echo "=== 48. Segunda pasada del arbitro SD (20-dic-2026) ==="
# Arreglos de la re-revision: importador de historicos, respuesta del satelite,
# listados de charts/vigilancia, .tmp en capturas, rebobinado de la pantalla OTA
# y comentarios de reloj.
if grep -q 's_import_fallido' main/data/historicos_sd.c \
   && [ "$(grep -c 's_import_fallido = true' main/data/historicos_sd.c)" -ge 5 ] \
   && grep -q 'est != DL_SD_OK' main/data/historicos_sd.c \
   && grep -q 'bombonas_cambio_importar' main/data/historicos_sd.c \
   && grep -q 'fallos_nvs' main/data/historicos_sd.c \
   && grep -q 'bombonas_cambio_importar' main/data/bombonas.h; then
    ok "el importador bloquea la exportacion ante cualquier fallo (NVS, lectura, parseo, version o estado)"
else
    mal "el importador de historicos puede perder en la tarjeta un apunte que fallo"
fi
if [ "$(grep -c 'rotacion: opendir de' main/log_capture/log_capture.c)" -ge 1 ] \
   && grep -q 'scan_ok = false' main/log_capture/log_capture.c; then
    ok "la rotacion de logs no borra si un opendir de carpeta de dia falla"
else
    mal "la rotacion de logs puede borrar con un listado incompleto"
fi
if grep -q 'hist_nvs_ok' main/portal/config_server_viaje.c \
   && ! grep -q 'pero NO en el historico NVS' main/portal/config_server_viaje.c; then
    ok "el apunte del satelite guarda el historico NVS antes de marcar el id (507 si falla)"
else
    mal "el apunte del satelite puede contestar 200 sin haberlo guardado en el historico NVS"
fi
if grep -q 'out->sd_ok = sd_ok && guardado_ok' main/data/repostajes.c \
   && grep -q 'out->sd_ok = sd_ok && guardado_ok' main/data/bombonas.c; then
    ok "los loaders avisan en sd_ok si la importacion no se pudo guardar en NVS"
else
    mal "los loaders pueden dar sd_ok=true tras fallar el guardado en NVS"
fi
if grep -q 'static bool get_latest_csv_path' main/portal/charts_svg.c \
   && grep -q 'err_io = true' main/portal/charts_svg.c; then
    ok "charts_svg distingue un fallo de listado/lectura de la SD (500 en vez de Sin datos)"
else
    mal "charts_svg puede pintar Sin datos cuando falla el listado de la SD"
fi
if [ "$(grep -c 'de->d_name + nlen - 4, ".tmp"' main/portal/data_export_tar.c)" -ge 2 ] \
   && grep -q 'de->d_name + nlen - 4, ".bak"' main/portal/data_export_tar.c; then
    ok "capturas.tar excluye los .tmp/.bak de capturas y de las entradas del tar"
else
    mal "capturas_recientes puede incluir un .tmp/.bak o gastar una plaza de captura"
fi
if grep -q 'bool \*error_out' main/portal/config_server_vigilancia.c \
   && grep -q 'sd_error' main/portal/config_server_vigilancia.c; then
    ok "la galeria de vigilancia devuelve error si un readdir de la SD falla"
else
    mal "la galeria de vigilancia puede devolver una lista parcial como completa"
fi
if grep -q 'rewound' main/portal/ota_pantalla.c; then
    ok "la pantalla OTA rebobina el .bin antes de servir desde la tarjeta si fallo la RAM"
else
    mal "la pantalla OTA puede servir desde un offset parcial si falla el camino de RAM"
fi
if ! grep -q 'mismo divisor' components/datalogger/datalogger.c \
   && ! grep -q 'mismo divisor' components/camera/camera.c \
   && ! grep -q 'divisor global' components/datalogger/datalogger.c; then
    ok "no quedan comentarios que atribuyan a la SD y al C6 un divisor de reloj compartido"
else
    mal "quedan comentarios obsoletos del divisor de reloj compartido con el C6"
fi

echo "=== 49. Actualizacion a ESP-IDF 5.5.7 y auditoria del 31-dic-2026 ==="
# La actualizacion a 5.5.7 arregla el aviso AR2026-009 de arranque de P4 y la
# propagacion de error de escritura SDMMC. En la variante B el bootloader de
# 5.5.7 crecia a 0x6160 y no cabia en 0x6000; con el log en WARN baja a 0x5820
# (2016 B libres). No subirlo a INFO sin volver a medir.
if grep -q '^CONFIG_BOOTLOADER_LOG_LEVEL_WARN=y$' sdkconfig.rev3_v2 \
   && grep -q '^CONFIG_BOOTLOADER_LOG_LEVEL=2$' sdkconfig.rev3_v2; then
    ok "bootloader B en WARN para que el IDF 5.5.7 quepa en la particion de 0x6000"
else
    mal "bootloader B vuelve a INFO: el binario de 5.5.7 probablemente ya no quepa"
fi
if grep -q 'driver_data = &s_gt911_cfg' main/esp_bsp.c \
   && grep -q 'transaction_timeout_ms = 100' main/esp_bsp.c \
   && grep -q 'intento < 3' main/esp_bsp.c; then
    ok "GT911: seleccion de direccion, timeout finito y 3 intentos siguen puestos"
else
    mal "GT911: se ha perdido la seleccion de direccion, el timeout o los reintentos de v6.7"
fi
if grep -q 'xTaskCreate(cfg_lifecycle_task, "cfg_life", 8192' main/portal/config_server_ap.c; then
    ok "cfg_life tiene 8192 B de pila: la escalera AP puede volcar todos los CSV"
else
    mal "cfg_life vuelve a 4096 B y puede desbordar la pila al volcar en la escalera AP"
fi

echo "=== 50. Observabilidad de arranque (v6.9, auditoria del 02-ene-2027) ==="
# La etapa de arranque en RTC_NOINIT y el volcado completo del coredump son lo
# que permite que el proximo fallo diga donde murio y deje la pila de main.
if grep -q 'watchdog_etapa_inicio();' main/main.c \
   && grep -q 'watchdog_etapa_marca(WD_ETAPA_DISPLAY)' main/main.c \
   && grep -q 'watchdog_etapa_marca(WD_ETAPA_NETWORK)' main/main.c \
   && grep -q 'watchdog_etapa_marca(WD_ETAPA_RUNNING)' main/main.c; then
    ok "app_main marca las etapas de arranque (display, red, ...) antes de cada init"
else
    mal "faltan marcas de etapa de arranque en main.c: un WDT volvera a ser 'causa desconocida'"
fi
if grep -q 'RTC_NOINIT_ATTR' main/watchdog.c \
   && grep -q 'WD_ETAPA_MAGIC' main/watchdog.c \
   && grep -q 'etapa de arranque previa' main/watchdog.c; then
    ok "la ultima etapa de arranque vive en RTC_NOINIT y se registra al arrancar"
else
    mal "la etapa de arranque no sobrevive al reset o no se registra"
fi
if grep -q 'esp_ota_get_bootloader_description' main/main.c \
   && grep -q 'efuse_hal_blk_version' main/main.c; then
    ok "el arranque registra bootloader real, revision de chip y blk_version"
else
    mal "no se puede saber que bootloader/chip tiene la placa desde el log"
fi
if grep -q 'log_capture_guardar_coredump_completo' main/log_capture/log_capture.c \
   && grep -q 'COREDUMP_FULL_PATH' main/log_capture/log_capture.c; then
    ok "el coredump completo se guarda en /sdcard/coredump antes de borrar la particion"
else
    mal "se sigue borrando el coredump completo sin guardar la pila de main"
fi
if grep -q 'watchdog_marca_reinicio_pedido();' main/portal/config_server_ap.c; then
    ok "la escalera AP marca su reinicio como pedido (ya no es un reset silencioso)"
else
    mal "la escalera AP puede seguir reiniciando sin dejar motivo"
fi
if grep -q 'aplicar_parche_esp_hosted.sh' scripts/grabar.sh \
   && grep -q 'aplicar_parche_esp_video.sh' scripts/grabar.sh; then
    ok "grabar.sh aplica los parches de esp_hosted/esp_video como release.sh y el CI"
else
    mal "grabar.sh puede compilar un binario de banco distinto del publicado"
fi
if grep -q 'esp_err_t e_set = nvs_set_u32(h, KEY_COUNT, v)' main/watchdog.c; then
    ok "el contador de resets comprueba el retorno de nvs_set_u32 (no solo el commit no-op)"
else
    mal "el contador de resets puede perder incrementos sin log"
fi
if grep -q 'perf_log_pilas' main/perf.c main/main.c; then
    ok "el final del arranque registra el high-water de las tareas"
else
    mal "no se mide la pila minima de las tareas al arrancar"
fi

echo
if [ "$fallos" -eq 0 ]; then
    echo "AUDITORIA OK"
else
    echo "AUDITORIA CON FALLOS: $fallos"
    exit 1
fi
