# RAM interna de la P4: dónde está y qué se ha movido a PSRAM (14-dic-2026)

Lo que va justo no es la flash (el binario de la v5.91 ocupa 3.525.968 B de
4.194.304: quedan **668 KB**, un 16 %), es la **RAM interna**. La PSRAM va
sobrada (32 MB; ~16 MB libres) y es donde se van moviendo los búferes que solo
toca la CPU.

> Este documento sustituye al del 29-sep-2026 (v3.35), que daba cifras viejas.
> El detalle de la auditoría de memoria del 10-dic está en
> `documentacion/AUDITORIA_MEMORIA_2026-12-10.md`; el de la SD, en
> `AUDITORIA_2026-12-12_SD.md`; el de LVGL, en `AUDITORIA_2026-12-12_LVGL.md`.

## Medido en la v5.91 (banco, 14-dic-2026)

| Qué | Valor | De dónde |
|---|---|---|
| Estáticos que quedan en DIRAM | **198.031 B de 576.464** (eran 216.023 en la v5.90) | `idf.py size` |
| `.bss` en RAM externa | 36,6 KB (anillo del datalogger, solar diario, galería, NE185, Ajustes, vigilancia, battery_history, apunte) | `idf.py size` / `nm` |
| Heap interno al arrancar (35 tareas) | **103,8 KB libres, mínimo 80,7 KB** | `GET /api/perf` |
| Heap interno con los 4 históricos abiertos (42 tareas) | **82,9 KB libres, mínimo 66,0 KB** | `GET /api/perf` |
| Buffer de dibujo de LVGL | **102.400 B (1024×50 px) en PSRAM** | log de arranque |
| Flush de LVGL | ~484 µs de media (máx. 2,1 ms en la medida); ~3 refrescos/s | `GET /api/perf` |
| NVS | 165/504 entradas usadas, 20 namespace(s) | log de arranque |

## Lo que se ha movido a PSRAM

Estáticos con `EXT_RAM_BSS_ATTR` (nunca se usan en interrupción ni los toca DMA
directamente; si algún día se usan así, hay que volver a mirarlo):

| Variable | Tamaño | Fichero |
|---|---|---|
| `s_flush_snapshot` | 14,3 KB | `components/battery_history/battery_history.c` (15-dic) |
| `s_buf` (anillo, 288 entradas) | 13,8 KB | `components/datalogger/datalogger.c` (09-dic; 288 desde 15-dic) |
| `s_dias` | 8,0 KB | `main/data/solar_daily.c` |
| `s_files` | 6,0 KB | `main/ui/vigilancia/gallery.c` |
| `html` | 6,0 KB | `main/portal/config_server_apunte.c` (15-dic) |
| `s_buf` (NE185) | 2,5 KB | `main/ne185_vlog.c` |
| Sesiones/nombres/búfer de vigilancia + `s_page_ctxs` | ~10 KB | `config_server_vigilancia.c`, `settings_panel.c` |

**Pilas de tarea en PSRAM** (`xTaskCreateWithCaps(..., MALLOC_CAP_SPIRAM)`, 15-dic):
`hist_sd` 12 KB, `bh_loader` 5 KB y `frigo_loader` 5 KB (22 KB de RAM interna
menos). Solo se movieron estas tres porque **solo leen la SD y esperan avisos**:
no llaman a NVS ni escriben flash. La guía de ESP-IDF es explícita: las
operaciones que apagan la caché (flash, NVS, OTA) tienen que correr en una tarea
con pila interna
(https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-guides/external-ram.html).
Por eso `bombhist` y `rephist` (8 KB cada una, pueden escribir NVS) y las tareas
de sistema/LVGL/HTTP/radio siguen con pila interna.

## Lo que queda en interna y se puede mejorar

- **Pilas**: la auditoría del 10-dic estimó ~177 KB en pilas de tarea. Quedan
  muchas en interna a propósito (LVGL 20 KB, httpd ligero 20 KB, radio/tareas del
  sistema); las candidatas claras serían las 5 tareas loader si se destruyen al
  cerrar su pantalla (hoy `hist_sd` 12 KB, `bh_loader` 5 KB, `frigo_loader` 5 KB
  ya están en PSRAM; `bombhist`/`rephist` 8 KB cada una siguen en interna).
- **httpd**: el pesado bajó de 20 a **12 KB** (15-dic, medido <1 KB usado); el
  ligero sigue a 20 KB porque `/captura` hace `lv_snapshot`.
- **Estáticos CPU-only que quedan**: `s_spiffs_files` 1,5 KB, `s_crudo` (GPS)
  1,5 KB, `s_vistos` (gastos) 2 KB, `s_previa`/`s_uso` de `perf` (~2 KB)… Son
  pequeños; solo se moverían con medida delante.
- **Flash**: las 4 Montserrat de fallback cuestan ~100 KB (hay 668 KB libres;
  no es urgente) y `CONFIG_LV_FONT_MONTSERRAT_32/36/46=y` sigue en `sdkconfig`
  aunque el enlazador no se las lleve (config muerta, no ocupa).

## Reglas que no se tocan

- Lo que toca un periférico por DMA va en RAM interna DMA-capaz; lo que solo toca
  la CPU, en PSRAM. Los bloques origen de `nvs_set_blob` no se mueven (la
  escritura de flash puede leerlos con la caché apagada).
- Nada de estáticos en PSRAM usados desde interrupciones o `esp_timer`.
- `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=512` (no 16 KB), y los knobs de la radio
  (`EH_HOST_PORT_DMA_PREFER_SPIRAM` + parche de buffers de paquete en PSRAM)
  siguen en `sdkconfig`/`sdkconfig.defaults`.

## Cómo se mide

- **En la pantalla**: *Ajustes → Acerca de*, `int X KB (min Y KB)`; en el log,
  la línea periódica de `heap_log_cb` (interno/DMA/PSRAM).
- **Por red**: `GET /api/perf` (admin) da heap interno libre/mayor/mínimo, SD y
  LVGL; con `/data/logs.tar` se baja el log de arranque.
- **Cuándo**: con la **cámara abierta y la galería cargando** es el momento de
  más consumo; el dato de arranque no basta.
