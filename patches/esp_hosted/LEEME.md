# Parches a esp_hosted (componente gestionado)

Los aplica `scripts/aplicar_parche_esp_hosted.sh` (idempotente), que se llama
desde `release.sh`, `scripts/verificar_todo.sh`, `build_p4.sh` y el CI.

## `0001-buffers-de-paquete-en-psram.patch`

**Qué hace:** `eh_host_port_dma_alloc()` pide los buffers grandes (≥4 KB; el de
cada paquete del SDIO mide 15.872 B) en **PSRAM**, alineados a línea de caché
como exige el SDMMC del P4, y cae a la RAM interna si no hay. La variante
alineada ya lo hacía desde la v5.79 para el staging de RX y el agregado de TX.

**Por qué:** con dos buffers de paquete en vuelo no queda RAM interna DMA para
el temporal de 4 KB del driver de la SD → `allocate_dma_buf … 0x101` y lecturas
que fallan. Visto en banco con la v5.80 (arbitraje de la SD del 12-dic-2026).

**Comprobación:** 10 min con la cabina conectada y la página «Tarjeta SD»
abierta; sin `mempool OOM` ni `0x101`; `DMA min` sin tocar cero.

Ver `patches/LEEME.md` (raíz de `patches/`) para el detalle y las trampas.
