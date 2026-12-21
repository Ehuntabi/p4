/* test_senso4s.c — pruebas de host del parser de anuncios Senso4s (sin placa) */
#include "data/senso4s.h"
#include <stdio.h>
#include <string.h>

static int fallos, pruebas;

static void ok(const char *que, int bien)
{
    pruebas++;
    if (bien) printf("  [ok]   %s\n", que);
    else { printf("  [MAL]  %s\n", que); fallos++; }
}

static void base(uint8_t d[12], uint8_t flags, uint8_t nivel, uint8_t bateria)
{
    memset(d, 0, 12);
    d[0] = flags;
    d[1] = nivel;
    d[2] = 0x12;
    d[3] = 0x34;
    d[4] = bateria;
    d[5] = 0x56;
    d[6] = 0xAA; d[7] = 0xBB; d[8] = 0xCC;
    d[9] = 0xDD; d[10] = 0xEE; d[11] = 0xFF;
}

int main(void)
{
    printf("== Senso4s: parser de anuncios BLE ==\n");
    uint8_t d[12];
    uint8_t addr[6] = {0xFF, 0xEE, 0xDD, 0xCC, 0xBB, 0xAA};
    senso4s_adv_t a;

    base(d, 0x85, 73, 90);   /* Basic, modo hogar */
    ok("Basic 73% / bat 90 / modo 5",
       senso4s_parse_adv(0x09CC, d, 12, addr, &a) &&
       !a.is_plus && a.level_pct == 73 && a.battery_pct == 90 &&
       a.usage_mode == 5 && a.error_code == 0 && a.anomalies == 0);

    base(d, 0x13, 42, 55);   /* Plus: alerta temperatura + modo caravana */
    ok("Plus con alerta de temperatura y modo caravana",
       senso4s_parse_adv(0x09CC, d, 12, addr, &a) &&
       a.is_plus && a.level_pct == 42 && a.usage_mode == 3 &&
       a.anomalies == SENSO4S_ALERTA_TEMPERATURA);

    base(d, 0x66, 100, 80);  /* Plus: motion(4)+incline(2), modo 6 invalido */
    ok("Plus motion+incline, modo invalido cae a hogar",
       senso4s_parse_adv(0x09CC, d, 12, addr, &a) &&
       a.is_plus && a.usage_mode == 5 &&
       a.anomalies == (SENSO4S_ALERTA_MOVIMIENTO | SENSO4S_ALERTA_INCLINACION));

    base(d, 0x85, 0xFF, 70);
    ok("0xFF = sin calibrar, sin nivel",
       senso4s_parse_adv(0x09CC, d, 12, addr, &a) &&
       a.level_pct == -1 && a.error_code == SENSO4S_ERROR_SIN_CAL);
    base(d, 0x85, 0xFC, 70);
    ok("0xFC = error de configuracion",
       senso4s_parse_adv(0x09CC, d, 12, addr, &a) &&
       a.level_pct == -1 && a.error_code == SENSO4S_ERROR_SETUP);
    base(d, 0x85, 0xFE, 10);
    ok("0xFE = pilas agotadas",
       senso4s_parse_adv(0x09CC, d, 12, addr, &a) &&
       a.level_pct == -1 && a.error_code == SENSO4S_ERROR_BATERIA);
    base(d, 0x85, 0xF2, 70);
    ok("0xF2 = alerta de inclinacion de arranque de ciclo",
       senso4s_parse_adv(0x09CC, d, 12, addr, &a) &&
       a.level_pct == -1 && a.anomalies == SENSO4S_ALERTA_INCLINACION);

    base(d, 0x85, 50, 90);
    ok("company ID desconocido se rechaza",
       !senso4s_parse_adv(0x02E1, d, 12, addr, &a));
    ok("anuncio corto se rechaza",
       !senso4s_parse_adv(0x09CC, d, 11, addr, &a));
    ok("0x0059 con MAC correcta y campos validos se acepta",
       senso4s_parse_adv(0x0059, d, 12, addr, &a) && a.level_pct == 50);
    d[4] = 101;
    ok("0x0059 con bateria >100 se rechaza",
       !senso4s_parse_adv(0x0059, d, 12, addr, &a));
    base(d, 0x85, 50, 90);
    d[0] = 0x80;   /* modo 0 invalido */
    ok("0x0059 con modo 0 se rechaza",
       !senso4s_parse_adv(0x0059, d, 12, addr, &a));

    printf("\n%d comprobaciones, %d fallos\n", pruebas, fallos);
    return fallos ? 1 : 0;
}
