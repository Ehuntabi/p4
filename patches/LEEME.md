# Parches a terceros (ESP-IDF y componentes gestionados)

Aquí van los arreglos **de terceros** que hacen falta para publicar, con el
motivo y las pruebas. Hay tres familias, cada una con su aplicador idempotente,
y las tres se llaman desde `release.sh`, `scripts/verificar_todo.sh`,
`build_p4.sh` y el CI:

- `patches/*.patch` — al **ESP-IDF instalado**
  (`scripts/aplicar_parche_idf.sh`).
- `patches/esp_video/*.patch` — al componente **esp_video** que el gestor baja
  a `managed_components/` (`scripts/aplicar_parche_esp_video.sh`). No se puede
  commitear ahí: `managed_components/` está en `.gitignore`.
- `patches/esp_hosted/*.patch` — al componente **esp_hosted**
  (`scripts/aplicar_parche_esp_hosted.sh`), por el mismo motivo.

**Estado con ESP-IDF v5.5.7 (31-dic-2026):** los dos parches de `patches/*.patch`
son no-op (5.5.7 ya trae el arreglo del memcpy con NULL y el del JPEG) y los de
`esp_video`/`esp_hosted` siguen siendo necesarios. v5.5.7 suma el aviso
AR2026-009 de arranque de ESP32-P4 (caché L1 sucia), el arreglo de propagación
de error de escritura multi-bloque del SDMMC y el aviso de que el auto-stop
CMD12 del SDMMC en P4 v3.2 sigue abierto (issue #19361). El bootloader de la
variante B no cabe con log en INFO: bajó a WARN (ver `CLAUDE.md`).

## `esp_hosted/0001-buffers-de-paquete-en-psram.patch`

**Qué hace:** `eh_host_port_dma_alloc()` pasa a pedir los buffers grandes
(≥4 KB, o sea el de cada paquete del SDIO: 15.872 B) en PSRAM con dirección y
tamaño alineados a línea de caché, y solo si no hay cae a la RAM interna de
antes. La variante alineada ya lo hacía con `CONFIG_EH_HOST_PORT_DMA_PREFER_SPIRAM`
desde la v5.79 (staging de RX y agregado de TX).

**Por qué:** en la P4 la RAM interna DMA-capaz es la que comparten la SD, la
cámara y la radio. Con dos buffers de paquete en vuelo (una ráfaga RX/TX o un
reintento atascado) no queda ni para el temporal de 4 KB del driver de la SD y
las lecturas fallan con `allocate_dma_buf: not enough mem, err=0x101`. Se
reprodujo en banco con la v5.80 navegando por Ajustes, con la cabina conectada.

**Cómo se comprueba:** arranque + 10 min con la cabina conectada y la página
«Tarjeta SD» abierta; no deben salir `mempool OOM` ni `0x101`, y el `DMA min`
del resumen de 10 min (o de `/api/perf`) no debe tocar cero. Si la PSRAM no
estuviera disponible, el parche no cambia nada (cae a interna).

**Si se sube esp_hosted de versión:** el parche puede no aplicar; el script
falla y el CI se pone en rojo (no se publica a ciegas). Revisar el fichero y
regenerar el parche.

## `idf-5.5.5-spi-null-memcpy.patch`

**Qué es:** el arreglo oficial de Espressif
[`6c1f0e7b59`](https://github.com/espressif/esp-idf/commit/6c1f0e7b59e) —
*"fix(driver_spi): avoid NULL memcpy when private DMA buffer setup fails"*
(28-jul-2026, PR [#18898](https://github.com/espressif/esp-idf/pull/18898)).
Toca 3 líneas de `components/esp_driver_spi` (`spi_master.c`, `spi_slave.c`,
`spi_slave_hd.c`).

**Por qué hace falta aquí:** cuando se publicó, el IDF fijado era **v5.5.5**
(etiquetado el 16-jul-2026), así que el arreglo era **posterior**. Desde el
29-nov-2026 el IDF es **5.5.6**, que ya lo lleva: el parche se queda como red de
seguridad (el aplicador lo detecta y no hace nada; si se volviera a un IDF
viejo, se aplicaría).

**Qué pasaba sin él (reproducido en la P4 el 22-sep-2026):** cuando se agota la
RAM interna DMA-capaz —con tráfico Wi-Fi fuerte, p. ej. sacando las capturas por
TCP— el `spi_master` no puede reservar su buffer temporal y entra en su ruta de
error. Allí `uninstall_priv_desc()` hacía `memcpy(destino, NULL, n)` porque
`buffer_to_rcv` nunca llegó a asignarse: **`Load access fault` y reinicio** en
vez de devolver el error. La cadena exacta del log, justo antes de cada panic:

```
E dma_utils: esp_dma_capable_malloc(196): Not enough heap memory
E H_SDIO_DRV: task still writing Rx data to queue!
E spi_master: setup_dma_priv_buffer(1214): Failed to allocate priv RX buffer
Guru Meditation Error: Core 0 panic'ed (Load access fault)
   MEPC: memcpy  <- uninstall_priv_desc (spi_master.c:1182)
   <- setup_priv_desc (clean_up) <- spi_device_polling_start <- sdspi_host_start_command
```

Solo se disparaba al abrir las pantallas que **leen la SD** (6, 7, 8 y a veces
21: históricos de batería/frigo/solar y Victron Keys), porque son las que meten
tráfico de tarjeta en ese momento. En uso normal no se ha visto: hace falta que
el hueco DMA baje a cero, y eso pide mucha transferencia seguida.

**Comprobado en placa (22-sep-2026), con una prueba que fuerza el fallo a
propósito** (comerse la RAM DMA hasta dejar el bloque mayor por debajo de lo que
necesita una transferencia de SD, y pedir la pantalla 6):

| IDF | Resultado |
|---|---|
| v5.5.5 sin parche | `Load access fault` + reinicio (3 veces, sin forzar nada) |
| v5.5.5 + este parche | `Failed to allocate priv TX buffer` ×7, **0 panics, 0 reinicios**, la placa sigue y suelta la memoria |

Con el parche, el fallo se degrada como debe: el driver de la SD ve el error
(`sdspi_host.c` lo comprueba y lo devuelve), la lectura falla y esa pantalla se
queda sin datos. Nada de reiniciar.

## `idf-5.5.5-jpeg-buffer-bounds.patch`

**Qué es:** dos arreglos oficiales de Espressif que entran en **5.5.6**, traídos
a la 5.5.5:

- [`ceb7443c4da`](https://github.com/espressif/esp-idf/commit/ceb7443c4da)
  *"fix(jpeg): validate encoder buffer sizes before header/DMA access"*: acota la
  cabecera JPEG al tamaño del búfer de salida y **rechaza búferes de entrada
  demasiado pequeños antes de programar el DMA**, para no corromper el heap ni
  leer fuera de rango.
- [`4196c7ae5c8`](https://github.com/espressif/esp-idf/commit/4196c7ae5c8)
  *"fix(jpeg): release platform mutex on semaphore/pm-lock allocation failure"*:
  suelta el mutex de la plataforma si falla la reserva del semáforo o del PM lock
  (antes se quedaba cogido y el siguiente que lo pidiera se bloqueaba).

**Por qué hace falta aquí:** cuando se publicó, el IDF fijado era **v5.5.5**,
anterior a los dos arreglos. Desde el 29-nov-2026 el IDF es **5.5.6**, que ya los
lleva: el parche se queda como red de seguridad (el aplicador lo detecta y lo
salta).

**Comprobado en placa (05-nov-2026)** con la P4 rev v1.3 e **IDF 5.5.5**:
compilado con el parche del JPEG, `GET /snapshot` responde **200** con un JPEG
de 960×528 (~88 KB) y el mismo color medio que sin parche (227,38,25 frente a
229,37,25: lo rojo es lo que tiene delante la cámara).

## `esp-video-2.5.0-csi-input-fmt.patch` (componente gestionado, ACTIVO)

**Qué pasaba (P4 rev v1.3, IDF 5.5.6):** el 5.5.6 refactorizó el driver
MIPI-CSI y `esp_video` 2.5.0 pedía la **conversión de formato en el puente CSI**
en su rama de chips viejos. El driver nuevo la rechaza si la revisión del chip
es menor que **v3.0**, y la P4 de pruebas es **rev v1.3**:

```
E CSI: esp_cam_new_csi_ctlr(207): failed to configure format conversion
E csi_video: csi_video_start(444): failed to start CSI ctlr
E camera: stream: STREAMON falla   -> /snapshot 503
```

Es un fallo conocido de Espressif
([issue #98](https://github.com/espressif/esp-video-components/issues/98)).

**Qué hace el parche:** en `src/device/esp_video_csi_format.c`, las dos ramas del
`#if` hacen lo mismo: la entrada del CSI es el formato pedido (el ISP ya lo
entrega), o sea ISP→CSI en passthrough.

**Por qué se retiró el 09-dic-2026 y volvió el mismo día:** se subió a esp_video
**2.6.0**, que trae el arreglo de serie (la guarda pasa a
`#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(5, 5, 6)`), y el parche se quitó. En
la P4 del banco la 2.6.0 salió mal por otra cosa: arrastra esp_cam_sensor 2.7 +
esp_ipa 2.5 + usb_host_uvc 2.6, y con ellos la placa perdió ~11 KB de RAM
interna/DMA de entrada y **cada `/snapshot` dejaba ~5,6 KB de DMA sin devolver**
(DMA 16,4 KB en reposo → 10,8 KB tras una foto → agotado a la tercera o cuarta:
la SD fallaba con `allocate_dma_buf`, el 1-wire se caía y `/snapshot` daba 503),
además de salir la foto en **tonos rosáceos**. Se volvió a la 2.5.0 y con ella
vuelve este parche (v5.61).

**Comprobado en placa (01-dic-2026), P4 de pruebas rev v1.3, IDF 5.5.6:** antes,
`E CSI: ... failed to configure format conversion` y `STREAMON falla`; después,
`GET /snapshot` **200** con JPEG de 960×528 (110-137 KB), **tres fotos
seguidas**, sin reinicios ni recuperaciones del sensor. La foto de prueba sale
azulada porque la habitación está iluminada con luz azul; el "1" blanco del
casco sale **neutro (255,255,255)**, que es lo que descarta un balance de
blancos roto. No se pudo probar en una placa v3.x (la del vehículo): el parche
deja el camino ISP→CSI passthrough, el mismo que ya usa la rama de IDF ≥ 6.0.
