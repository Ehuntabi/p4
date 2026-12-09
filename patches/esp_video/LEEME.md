# Parches a esp_video (componente gestionado)

Ahora mismo **no hay ninguno**: desde la 2.6.0 el arreglo del CSI que necesitaba
la P4 de pruebas viene de serie en el componente (issue #98 de
esp-video-components), y el script que los aplicaba
(`scripts/aplicar_parche_esp_video.sh`) se queda como **comprobación**: si el
componente pierde ese arreglo, se pone en rojo y no se publica.

## Lo que había (histórico, ya no se aplica)

`esp-video-2.5.0-csi-input-fmt.patch` (01-dic-2026 → 09-dic-2026). Con esp_video
**2.5.0** e IDF **5.5.6**, la rama de chips viejos (`#if ESP_IDF_VERSION < 6.0.0`)
ponía como entrada del CSI el formato del **sensor** (RAW10) en vez del que
entrega el ISP, y el puente CSI de las P4 anteriores a la rev v3.0 no sabe hacer
esa conversión:

```
E CSI: esp_cam_new_csi_ctlr(207): failed to configure format conversion
E csi_video: csi_video_start(444): failed to start CSI ctlr
E camera: stream: STREAMON falla   -> /snapshot 503
```

El parche dejaba las dos ramas del `#if` iguales (CSI en bypass), que es lo que
ya hacía la rama de IDF ≥ 6.0. Comprobado en placa el 01-dic-2026: `/snapshot`
200 con JPEG de 960×528, tres fotos seguidas, sin reinicios.

**Por qué ya no hace falta:** esp_video 2.6.0 cambió esa guarda a
`#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(5, 5, 6)` con el mismo criterio, así
que con el IDF de este proyecto (5.5.6) el CSI va en bypass sin tocar nada. Si
algún día se vuelve a una versión anterior, hay que recuperar el parche de
`git log -- patches/esp_video/`.

**Qué comprueba el script ahora:** que
`managed_components/espressif__esp_video/src/device/esp_video_csi_format.c`
lleve esa guarda de la 5.5.6. Es el mismo guardián de antes, sin el parche.
