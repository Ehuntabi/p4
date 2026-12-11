#pragma once
/* apunte_campos.h — numeros de un apunte a mano: parseo y topes, en un sitio.
 *
 * POR QUE EXISTE (11-dic-2026). Los mismos cuatro numeros (importe, litros, km,
 * precio) y el de cuantas se teclean en TRES sitios: el formulario del portal,
 * el JSON de la app y la pantalla de la P4. Tener los topes y el "104,12 vale,
 * 104.12 tambien, pero 1,2,3 no" copiado en cada uno es la clase de duplicado
 * que un dia se separa: el portal acepta 100.000 y la pantalla 10.000 y el
 * apunte entra por una puerta y no por la otra.
 *
 * Aqui no hay LVGL, ni NVS, ni tarjeta: solo texto que entra y numeros que
 * salen. Por eso se prueba en host (test/test_apunte_campos.c).
 *
 * La coma decimal es la que se teclea en castellano, y en el teclado de la
 * pantalla (numerico) la coma es la tecla del punto. Un punto tambien vale. */

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Los TOPES, en un solo sitio. Si algun dia hay que subirlos, se suben aqui y
 * cambian las tres puertas a la vez (y la prueba de host lo dice). */
#define APUNTE_IMPORTE_MAX   100000.0   /* euros */
#define APUNTE_LITROS_MAX      2000.0   /* litros */
#define APUNTE_KM_MAX       2000000.0   /* km */
#define APUNTE_PRECIO_MAX    100000.0   /* euros por bombona */
#define APUNTE_CUANTAS_MAX         99   /* bombonas en una compra */
#define APUNTE_CUANTAS_MIN          1

/* Desde cuando se puede apuntar algo a mano. Por debajo de esta fecha la NVS
 * RECHAZA el apunte en silencio (repostajes.c/bombonas.c exigen epoch >= 1e9) y
 * el CSV se queda escrito: el apunte saldria en la tarjeta y NO en el historico
 * de la pantalla. Se usa el mismo umbral que la comprobacion de "no es del
 * futuro" (2020), que es desde cuando la P4 tiene reloj creible. */
#define APUNTE_EPOCH_MIN 1577836800LL   /* 2020-01-01 00:00 UTC */

/* ¿La fecha del apunte entra en lo que se puede guardar de verdad? (2020 en
 * adelante; el "no del futuro" se mira aparte porque depende del reloj). */
bool apunte_fecha_creible(unsigned long epoch);

/* Los campos numericos de un apunte. Cada uno tiene su rango; el nombre y el
 * limite se usan para componer el mensaje de error, para que las tres puertas
 * digan lo mismo con las mismas palabras. */
typedef enum {
    APUNTE_CAMPO_IMPORTE = 0,
    APUNTE_CAMPO_LITROS,
    APUNTE_CAMPO_KM,
    APUNTE_CAMPO_PRECIO,
    APUNTE_CAMPO_CUANTAS,
} apunte_campo_t;

/* Texto tecleado -> numero. Acepta "104,12", "104.12" y espacios alrededor;
 * rechaza "", "abc", "1,2,3", "12abc" y lo que no sea finito (NaN/inf). */
bool apunte_numero(const char *texto, double *out);

/* ¿El numero cae dentro de lo que admite su campo?
 *   importe  > 0      y <= APUNTE_IMPORTE_MAX
 *   litros   > 0      y <= APUNTE_LITROS_MAX     (opcional: 0 = no se anoto)
 *   km       >= 0     y <= APUNTE_KM_MAX         (opcional)
 *   precio   > 0      y <= APUNTE_PRECIO_MAX
 *   cuantas  entero 1..APUNTE_CUANTAS_MAX
 * OJO: litros y km a 0 son "no se sabe", no un error de rango; quien llama
 * decide si el campo es opcional (el portal y la pantalla no lo mandan vacio). */
bool apunte_campo_vale(apunte_campo_t campo, double v);

/* "El importe", "Los litros"... para empezar una frase de error. */
const char *apunte_campo_nombre(apunte_campo_t campo);

/* "tiene que ser mayor que 0 y no pasar de 100.000" y sus hermanos. */
const char *apunte_campo_limite(apunte_campo_t campo);

#ifdef __cplusplus
}
#endif
