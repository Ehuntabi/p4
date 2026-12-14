/* Secretos de la copia de configuracion (14-dic-2026).
 *
 * POR QUE EXISTE: la copia de ajustes de la SD (config_backup.json) nacio sin
 * las claves AES de los Victron ni la del Wi-Fi "por seguridad" porque se
 * sirve por HTTP en /data/config.tar. El 14-dic-2026 una placa del banco
 * perdio la NVS entera (se grabo el .bin -full a 0x0, que borra la NVS) y con
 * ella las claves de los Victron: hubo que volver a escribirlas a mano. La
 * copia tiene que devolver eso.
 *
 * COMO SE CIFRA: el objeto JSON de secretos (Wi-Fi, administracion y claves
 * AES) se cifra con AES-256-GCM. La clave sale de un SHA-256 con dominio fijo
 * y la MAC de la placa que hizo la copia; la MAC viaja en el propio objeto
 * (no es un secreto) para poder descifrar tambien al restaurar en OTRA placa.
 * Asi no hay ninguna clave que el dueno tenga que recordar ni que se rompa si
 * cambia la clave de administracion.
 *
 * QUE PROTEGE Y QUE NO (honestidad): evita que las claves vayan en claro en el
 * JSON, en la tarjeta y en config.tar (un curioso o un fichero que se comparte
 * por error no las lee). NO es secreto fuerte contra quien conozca el formato y
 * tenga el fichero: la puerta de verdad es que /data/config.tar pide la clave
 * de administracion (REQUIRE_AUTH_STRICT). La tarjeta hay que guardarla como
 * algo privado igual que antes. Mismo criterio que el comentario de
 * config_backup.c. */
#ifndef MAIN_DATA_BACKUP_SECRETOS_H
#define MAIN_DATA_BACKUP_SECRETOS_H

#include <stdbool.h>
#include <stddef.h>
#include "cJSON.h"

/* MAC de esta placa como "AA:BB:CC:DD:EE:FF". Devuelve false si falla. */
bool backup_mac_placa(char *out, size_t n);

/* Cifra 'secretos' (objeto JSON) y devuelve el objeto que se guarda bajo
 * "secrets": {alg, mac, nonce, tag, data} (base64). NULL si falla.
 * 'mac' es la MAC de la placa que exporta (ver backup_mac_placa). */
cJSON *backup_secretos_cifrar(const char *mac, const cJSON *secretos);

/* Al reves: descifra el objeto "secrets" usando la MAC que lleva dentro y
 * devuelve el JSON de secretos ya parseado. NULL si falta, esta corrupto o no
 * valida (GCM comprueba la etiqueta). */
cJSON *backup_secretos_descifrar(const cJSON *blob);

#endif
