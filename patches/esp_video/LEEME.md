# Parches a esp_video (componente gestionado)

## `esp-video-2.5.0-csi-input-fmt.patch` (ACTIVO desde la v5.61, 09-dic-2026)

**Por qué está aquí otra vez:** el 09-dic-2026 se probó esp_video **2.6.0**, que
trae este mismo arreglo de serie (issue #98), y se retiró el parche. La prueba en
la P4 del banco salió mal por otro lado: la 2.6.0 arrastra esp_cam_sensor 2.7 +
esp_ipa 2.5, y con ellos la placa perdió ~11 KB de RAM interna/DMA de entrada y
**cada `/snapshot` se dejaba ~5,6 KB de DMA sin devolver** (medido: DMA 16,4 KB en
reposo → 10,8 KB tras una foto → agotado a la tercera o cuarta, con la SD
fallando por `allocate_dma_buf` y la foto en tonos rosáceos). Se volvió a la
**2.5.0** y con ella vuelve este parche.

**Qué pasa sin él (P4 rev v1.3, IDF 5.5.6):** el 5.5.6 refactorizó el driver
MIPI-CSI y esp_video 2.5.0 pide, en la rama de chips viejos, una conversión
RAW10 → RGB565 que el driver rechaza si la revisión del chip es menor que v3.0:

```
E CSI: esp_cam_new_csi_ctlr(207): failed to configure format conversion
E csi_video: csi_video_start(444): failed to start CSI ctlr
E camera: stream: STREAMON falla   -> /snapshot 503
```

**Qué hace:** en `src/device/esp_video_csi_format.c`, las dos ramas del `#if`
quedan iguales: la entrada del CSI es el formato pedido (el ISP ya lo entrega),
o sea ISP→CSI en passthrough.

**Comprobado en placa (01-dic-2026), P4 de pruebas rev v1.3, IDF 5.5.6:** antes,
`E CSI: ... failed to configure format conversion` y `STREAMON falla`; después,
`GET /snapshot` **200** con JPEG de 960×528 (110-137 KB), **tres fotos
seguidas**, sin reinicios ni recuperaciones del sensor.

**Cuándo se puede quitar:** cuando se suba a esp_video **2.6.0 o superior** (lo
lleva de serie) y se compruebe en la placa que ni el color ni el consumo de DMA
se estropean. El script `scripts/aplicar_parche_esp_video.sh` es el que guarda
esa puerta: si el componente cambia y el parche ya no aplica, falla y el CI se
pone en rojo.
