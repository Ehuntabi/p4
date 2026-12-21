#!/usr/bin/env bash
# Corre los tests que no necesitan hardware.
set -euo pipefail
cd "$(dirname "$0")/.."
echo "=== test del protocolo mini_proto ==="
gcc -std=gnu11 -Wall -Wextra -I. -o /tmp/test_mini_proto test/test_mini_proto.c
/tmp/test_mini_proto
echo "=== test del mensaje de navegacion P4 -> cabina (mini_nav) ==="
gcc -std=gnu11 -Wall -Wextra -I. -o /tmp/test_nav test/test_nav.c
/tmp/test_nav
echo "=== test del odometro GPS (estimacion de tuneles por recta) ==="
gcc -std=gnu11 -Wall -Wextra -Imain -o /tmp/test_trip_odo test/test_trip_odo.c main/data/trip_odo.c -lm
/tmp/test_trip_odo
echo "=== test de la propiedad del viaje (dueno de las operaciones) ==="
bash test/test_viaje_dueno.sh
echo "=== test del TOKEN de las pantallas (forzar: dev + token) ==="
bash test/test_viaje_token.sh
echo "=== test del cierre del viaje (idempotente: el rename de FatFs no pisa) ==="
bash test/test_viaje_cierre.sh
echo "=== test del 'fin' no repetido (el diario ya lo tiene: no se escribe otro) ==="
bash test/test_viaje_dupe_fin.sh
echo "=== test de ENTRADA HOSTIL (lo que se teclea no es lo que se espera) ==="
# Necesita el cJSON del IDF para la parte de la P4 (igual que test_viaje_dueno):
# en CI el workflow ya pasa IDF_PATH=/tmp/idf; en local lo busca solo en
# ~/.espressif/esp-idf-5.5.
bash test/entrada_hostil.sh
echo "=== test de la ventana del modo nocturno (horas, sin placa) ==="
# Con alarma_logica.c dentro: la capa de noche de las alarmas (A1-N4).
gcc -std=gnu11 -Wall -Wextra -o /tmp/test_night_window test/test_night_window.c main/night_window.c main/alarma_logica.c
/tmp/test_night_window
echo "=== test de la ganancia del sensor (se lee de ctrl.value, no de p_u8) ==="
gcc -std=gnu11 -Wall -Wextra -o /tmp/test_cam_ganancia test/test_cam_ganancia.c components/camera/cam_ganancia.c
/tmp/test_cam_ganancia
echo "=== test de la alarma de nivel (histeresis 60 s / 10 min y acuse por episodio) ==="
gcc -std=gnu11 -Wall -Wextra -Imain -o /tmp/test_alarma_logica test/test_alarma_logica.c main/alarma_logica.c
/tmp/test_alarma_logica
echo "=== test del parser de bombonas.csv (compras: cabecera por nombre y fechas) ==="
gcc -std=gnu11 -Wall -Wextra -Imain -o /tmp/test_bombona_csv test/test_bombona_csv.c main/data/bombona_csv.c
/tmp/test_bombona_csv
echo "=== test del archivo completo de apuntes (vehiculo/apuntes.csv) ==="
gcc -std=gnu11 -Wall -Wextra -Imain -o /tmp/test_apunte_archivo test/test_apunte_archivo.c main/data/apunte_archivo.c
/tmp/test_apunte_archivo
echo "=== test de la media del congelador por nivel de termostato ==="
gcc -std=gnu11 -Wall -Wextra -Imain -o /tmp/test_termo_media test/test_termo_media.c main/data/termo_media.c -lm
/tmp/test_termo_media
echo "=== test del parser de una linea del registro del frigo (columnas opcionales) ==="
gcc -std=gnu11 -Wall -Wextra -Imain -o /tmp/test_frigo_csv test/test_frigo_csv.c main/data/frigo_csv.c -lm
/tmp/test_frigo_csv
echo "=== test del saneador de UTF-8 (nombres de la tarjeta en las paginas) ==="
gcc -std=gnu11 -Wall -Wextra -Imain -o /tmp/test_texto_utf8 test/test_texto_utf8.c main/data/texto_utf8.c
/tmp/test_texto_utf8
echo "=== test del publicador de .tmp (nombre bueno pisando al de antes) ==="
gcc -std=gnu11 -Wall -Wextra -Imain -o /tmp/test_fs_publicar test/test_fs_publicar.c main/data/fs_publicar.c
/tmp/test_fs_publicar
echo "=== test de los numeros de un apunte a mano (coma decimal, topes y cuantas enteras) ==="
gcc -std=gnu11 -Wall -Wextra -Imain -o /tmp/test_apunte_campos test/test_apunte_campos.c main/data/apunte_campos.c -lm
/tmp/test_apunte_campos
echo "=== test del CSV de bombonas de /data/bombonas.csv (mezcla, duracion y filas enteras) ==="
gcc -std=gnu11 -Wall -Wextra -Imain -o /tmp/test_bombonas_export test/test_bombonas_export.c main/data/bombonas_export.c
/tmp/test_bombonas_export
echo "=== test del estimador de gas del frigo (onda, ruido, 12V/220V) ==="
gcc -std=gnu11 -Wall -Wextra -Imain -o /tmp/test_gas_frigo_logica test/test_gas_frigo_logica.c main/data/gas_frigo_logica.c -lm
/tmp/test_gas_frigo_logica
echo "=== test del parser de repostajes.csv (cabecera por nombre, km opcional y fechas) ==="
gcc -std=gnu11 -Wall -Wextra -Imain -o /tmp/test_repostaje_csv test/test_repostaje_csv.c main/data/repostaje_csv.c main/data/bombona_csv.c
/tmp/test_repostaje_csv
echo "=== test de la suma de gastos por mes (CSV de los viajes) ==="
gcc -std=gnu11 -Wall -Wextra -Imain -o /tmp/test_gastos test/test_gastos.c main/data/gastos_logica.c -lm
/tmp/test_gastos
echo "=== test del parser de anuncios Senso4s (BLE del nivel de bombona) ==="
gcc -std=gnu11 -Wall -Wextra -Werror -Imain -o /tmp/test_senso4s test/test_senso4s.c main/data/senso4s.c
/tmp/test_senso4s
echo "=== test de la validacion del firmware de las pantallas (OTA) ==="
bash test/test_pantalla_fw.sh
echo "=== test de la actividad del portal (quien cuenta como cliente) ==="
bash test/portal_actividad.sh
