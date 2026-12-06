/* test_alarma_logica.c — la tabla de la alarma de nivel, en el PC.
 *
 * Comprueba el caso que reporto el dueno (01-dic-2026): deposito justo en el
 * limite, chapoteo 0 -> 1/4 -> 0, y que el silencio NO se pierda con el
 * vaiven; que la salida necesite 10 min; que la noche calle solo el pitido; y
 * que un episodio nuevo vuelva a sonar. Se compila con main/alarma_logica.c,
 * sin LVGL, sin red y sin placa. */
#include <stdio.h>
#include <stdbool.h>

#include "alarma_logica.h"

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FALLO: %s\n", msg); return 1; } \
} while (0)

typedef struct { bool activa, silenciada, pitido; } salida_t;

static salida_t ev(alarma_nivel_t *a, bool condicion, bool noche, uint32_t ahora_ms)
{
    salida_t s = {0};
    alarma_nivel_eval(a, condicion, noche, ahora_ms,
                      &s.activa, &s.silenciada, &s.pitido);
    return s;
}

int main(void)
{
    const uint32_t t0 = 1000;          /* lv_tick no empieza en 0 */
    const uint32_t ENTRADA = ALARMA_NIVEL_ENTRADA_MS;
    const uint32_t SALIDA  = ALARMA_NIVEL_SALIDA_MS;
    const uint32_t PITIDO   = ALARMA_NIVEL_PITIDO_MS;
    salida_t s;

    alarma_nivel_t a;
    alarma_nivel_init(&a);

    /* 1) El episodio no empieza hasta el minuto. */
    s = ev(&a, true, false, t0);
    CHECK(!s.activa && !s.silenciada && !s.pitido, "condicion nueva no puede estar activa ya");
    s = ev(&a, true, false, t0 + ENTRADA - 1);
    CHECK(!s.activa && !s.pitido, "a 1 ms del minuto no puede estar activa");
    s = ev(&a, true, false, t0 + ENTRADA);
    CHECK(s.activa && !s.silenciada && s.pitido, "al minuto: activa y primer pitido");

    /* 2) El pitido respeta los 5 min. */
    s = ev(&a, true, false, t0 + ENTRADA + 1000);
    CHECK(s.activa && !s.pitido, "no puede repetir el pitido antes de 5 min");
    s = ev(&a, true, false, t0 + ENTRADA + PITIDO);
    CHECK(s.activa && s.pitido, "a los 5 min vuelve a pitar");

    /* 3) El acuse aguanta el vaiven del deposito y NO se borra con un 1/4. */
    alarma_nivel_silenciar(&a);
    s = ev(&a, true, false, t0 + ENTRADA + PITIDO + 1000);
    CHECK(s.activa && s.silenciada && !s.pitido, "silenciada: sigue activa, sin pitido");
    s = ev(&a, false, false, t0 + ENTRADA + PITIDO + 2000);   /* el 1/4 */
    CHECK(s.activa && s.silenciada && !s.pitido, "un 1/4 de un momento no despeja ni borra el acuse");
    s = ev(&a, false, false, t0 + ENTRADA + PITIDO + 2000 + SALIDA - 1);
    CHECK(s.activa && s.silenciada, "a 1 ms de los 10 min sigue activa y acusada");
    s = ev(&a, true, false, t0 + ENTRADA + PITIDO + 3000);    /* vuelve a 0 */
    CHECK(s.activa && s.silenciada && !s.pitido, "vuelve a 0: sigue silenciada");

    /* 4) La salida de verdad: 10 min sin condicion. */
    uint32_t t = t0 + ENTRADA + PITIDO + 10000;
    s = ev(&a, false, false, t);
    CHECK(s.activa && s.silenciada, "la salida no es instantanea");
    s = ev(&a, false, false, t + SALIDA);
    CHECK(!s.activa && !s.silenciada && !s.pitido, "a los 10 min despejada y acuse borrado");

    /* 5) Episodio nuevo: vuelve a sonar (la seguridad no se pierde). */
    t = t + SALIDA + 1000;
    s = ev(&a, true, false, t);
    CHECK(!s.activa && !s.pitido, "episodio nuevo: espera su minuto");
    s = ev(&a, true, false, t + ENTRADA);
    CHECK(s.activa && !s.silenciada && s.pitido, "episodio nuevo: activa y pita");

    /* 6) De noche: el aviso visual sigue, el pitido se calla; de dia pita ya. */
    t = t + ENTRADA + 1000;
    s = ev(&a, true, true, t);
    CHECK(s.activa && !s.silenciada && !s.pitido, "de noche: activa pero sin pitido");
    s = ev(&a, true, false, t + 1000);
    CHECK(s.activa && s.pitido, "al hacerse de dia pita enseguida");

    /* 7) Boton de altavoz: alterna el acuse y al volver pita ya. */
    alarma_nivel_silenciar(&a);
    s = ev(&a, true, false, t + 2000);
    CHECK(s.silenciada && !s.pitido, "silenciada desde el boton");
    alarma_nivel_alternar(&a);
    s = ev(&a, true, false, t + 3000);
    CHECK(!s.silenciada && s.pitido, "al volver a sonar, pita ya");

    /* 8) Una alarma nunca activa no se puede silenciar. */
    alarma_nivel_t b;
    alarma_nivel_init(&b);
    alarma_nivel_silenciar(&b);
    CHECK(!alarma_nivel_silenciada(&b), "no se silencia un episodio que no existe");

    printf("test_alarma_logica: OK (entrada %us, salida %umin, pitido %umin)\n",
           (unsigned)(ENTRADA / 1000u), (unsigned)(SALIDA / 60000u),
           (unsigned)(PITIDO / 60000u));
    return 0;
}
