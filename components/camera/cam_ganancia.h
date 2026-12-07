#pragma once
/* Lectura del indice de ganancia del sensor (V4L2_CID_GAIN, menu 0..191).
 *
 * Vive aparte de camera.c para poder probarla en el PC con un doble de ioctl
 * (test/test_cam_ganancia.c). El fallo que motiva el fichero (auditoria del
 * 07-dic-2026, A1-N1) no lo cazaba ningun grep: el codigo parecia pedir el
 * valor con .p_u8 y compilaba, pero esp_video escribe en la union ctrl.value
 * y no por el puntero, asi que el valor se quedaba siempre en -1. */

/* Indice de ganancia del sensor: -1 si el driver no lo expone o el ioctl
 * falla (entonces el gate de noche queda desactivado y todo sigue como antes).
 * Es una lectura cacheada del driver, sin I2C. */
int cam_ganancia_indice(int fd);
