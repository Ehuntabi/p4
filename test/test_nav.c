/* test_nav.c — Test del mensaje de navegacion P4 -> cabina (mini_nav).
 *
 * POR QUE EXISTE: mini_nav es un mensaje NUEVO y APARTE del mini_msg (ver
 * main/net/mini_proto.h). Lo va a parsear la cabina byte a byte y una cabina
 * vieja ni lo escucha; si aqui se mueve un offset o cambia la zona que cubre el
 * CRC, las dos placas dejan de entenderse sin que falle ningun build. Como el
 * mini_msg, se comprueba en el PC.
 *
 * NO se prueba build_nav() (vive en udp_tx.c y arrastra medio ESP-IDF): se
 * prueban las dos cosas que son el contrato con la otra placa -- los bytes de
 * un mensaje conocido y el CRC32 de los 20 primeros, con el mismo polinomio que
 * usa esp_crc32_le (reflejado 0xEDB88320, el de zlib) --.
 *
 * Corre en el PC (no necesita hardware):
 *     gcc -std=gnu11 -I. -o /tmp/t test/test_nav.c && /tmp/t
 */
#include <stdio.h>
#include <string.h>
#include "main/net/mini_proto.h"

static int fallos = 0;
#define COMPROBAR(cond, txt) do { \
    if (cond) { printf("  ok   %s\n", txt); } \
    else { printf("  FALLO %s\n", txt); fallos++; } } while (0)

/* CRC32 estandar, el mismo que esp_crc32_le de la IDF (que es el de zlib):
 * reflejado, polinomio 0xEDB88320, inicial 0 y complemento final. */
static uint32_t crc32_le(const void *datos, int n)
{
    const unsigned char *b = (const unsigned char *)datos;
    uint32_t crc = 0xFFFFFFFFu;
    for (int i = 0; i < n; i++) {
        crc ^= b[i];
        for (int k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
        }
    }
    return ~crc;
}

int main(void)
{
    printf("test_nav (mensaje de navegacion v%d, puerto %d)\n",
           MINI_NAV_VERSION, MINI_NAV_UDP_PORT);

    /* 1. Tamano y distribucion: el contrato con la cabina. */
    COMPROBAR(sizeof(mini_nav_t) == 24, "el mensaje mide 24 bytes");
    COMPROBAR(offsetof(mini_nav_t, magic)       == 0,  "magic en 0");
    COMPROBAR(offsetof(mini_nav_t, version)     == 1,  "version en 1");
    COMPROBAR(offsetof(mini_nav_t, has)         == 2,  "has en 2");
    COMPROBAR(offsetof(mini_nav_t, lat_e7)      == 4,  "lat_e7 en 4");
    COMPROBAR(offsetof(mini_nav_t, lon_e7)      == 8,  "lon_e7 en 8");
    COMPROBAR(offsetof(mini_nav_t, curso_centi) == 12, "curso_centi en 12");
    COMPROBAR(offsetof(mini_nav_t, vel_centi)   == 14, "vel_centi en 14");
    COMPROBAR(offsetof(mini_nav_t, epoch_local) == 16, "epoch_local en 16");
    COMPROBAR(offsetof(mini_nav_t, crc32)       == 20, "crc32 en 20");
    COMPROBAR(offsetof(mini_nav_t, crc32) == sizeof(mini_nav_t) - 4,
              "no hay relleno oculto: el crc cierra el mensaje");

    /* 2. Constantes del sobre: magic, version y puerto propio. El puerto es lo
     *    que evita que una cabina vieja confunda este mensaje con la telemetria
     *    (o con el latido) y lo rechace como si fuera un mini_msg corrupto. */
    COMPROBAR(MINI_NAV_MAGIC == 'N', "magic = 'N'");
    COMPROBAR(MINI_NAV_VERSION == 1, "la version es la 1");
    COMPROBAR(MINI_NAV_UDP_PORT == 4244, "el puerto es el 4244");
    COMPROBAR(MINI_NAV_UDP_PORT != MINI_PROTO_UDP_PORT,
              "no comparte puerto con la telemetria");
    COMPROBAR(MINI_NAV_UDP_PORT != MINI_LATIDO_UDP_PORT,
              "no comparte puerto con el latido");

    /* 3. El protocolo de telemetria NO se ha tocado: el nav va aparte. */
    COMPROBAR(sizeof(mini_msg_t) == 40, "el mini_msg sigue midiendo 40 bytes");
    COMPROBAR(MINI_PROTO_VERSION == 6, "la telemetria sigue en la version 6");

    /* 4. Los bytes de un mensaje conocido, que es lo que viaja por el aire.
     *    Ejemplo: Madrid, rumbo 359,99 grados, 12,34 km/h. */
    mini_nav_t nv;
    memset(&nv, 0, sizeof nv);
    nv.magic       = MINI_NAV_MAGIC;
    nv.version     = MINI_NAV_VERSION;
    nv.has         = 1;
    nv.lat_e7      = 404167750;    /* 40,4167750 N */
    nv.lon_e7      = -37037902;    /* -3,7037902 E */
    nv.curso_centi = 35999;        /* 359,99 grados */
    nv.vel_centi   = 1234;         /* 12,34 km/h */
    nv.epoch_local = 1789762971u;

    const unsigned char *b = (const unsigned char *)&nv;
    COMPROBAR(b[0] == 'N' && b[1] == 1, "el sobre empieza por 'N', version 1");
    COMPROBAR(b[2] == 1 && b[3] == 0, "has = 1 y el relleno a cero");
    {
        size_t o = offsetof(mini_nav_t, lat_e7);
        COMPROBAR(b[o] == 0x46 && b[o + 3] == 0x18,
                  "la latitud va en little-endian en su offset");
    }
    {
        size_t o = offsetof(mini_nav_t, lon_e7);
        COMPROBAR(b[o] == 0xB2 && b[o + 3] == 0xFD,
                  "la longitud negativa conserva el signo en los bytes");
    }
    {
        size_t o = offsetof(mini_nav_t, curso_centi);
        COMPROBAR(b[o] == 0x9F && b[o + 1] == 0x8C,
                  "el rumbo va en centesimas de grado en su offset");
        o = offsetof(mini_nav_t, vel_centi);
        COMPROBAR(b[o] == 0xD2 && b[o + 1] == 0x04,
                  "la velocidad va en centesimas de km/h en su offset");
    }
    {
        size_t o = offsetof(mini_nav_t, epoch_local);
        COMPROBAR(b[o] == 0x9B && b[o + 3] == 0x6A,
                  "la marca de tiempo ocupa 4 bytes en su offset");
    }

    /* 5. El CRC cubre los 20 primeros bytes, como dice el comentario del
     *    struct. El valor esta calculado fuera (zlib), no con esta misma
     *    funcion: si alguien mueve la zona protegida, deja de cuadrar. */
    const uint32_t crc = crc32_le(&nv, (int)offsetof(mini_nav_t, crc32));
    COMPROBAR(crc == 0x952F4210u, "CRC32 de los 20 primeros bytes (0x952F4210)");
    nv.crc32 = crc;

    /* 6. Con has = 0 el CRC tambien va: "sin GPS" no puede confundirse con un
     *    paquete roto. Los campos de posicion van a cero y solo quedan el
     *    sobre y la hora. */
    mini_nav_t sin;
    memset(&sin, 0, sizeof sin);
    sin.magic       = MINI_NAV_MAGIC;
    sin.version     = MINI_NAV_VERSION;
    sin.epoch_local = 1789762971u;
    const uint32_t crc_sin = crc32_le(&sin, (int)offsetof(mini_nav_t, crc32));
    COMPROBAR(crc_sin == 0xDD73F740u, "CRC32 del mensaje sin fix (0xDD73F740)");
    COMPROBAR((int32_t)sin.lat_e7 == 0 && (int32_t)sin.lon_e7 == 0 &&
              sin.curso_centi == 0 && sin.vel_centi == 0,
              "sin fix, lat/lon/curso/vel a cero");

    printf(fallos ? "\n%d FALLOS\n" : "\nTODO CORRECTO\n", fallos);
    return fallos ? 1 : 0;
}
