#pragma once
/* alarma_logica.h — la alarma de NIVEL (agua limpia en reserva / grises llenas)
 * como una maquina de estados pura, sin LVGL, sin red y sin reloj: se prueba en
 * el PC con test/test_alarma_logica.c.
 *
 * POR QUE EXISTE (01-dic-2026, reportado por el dueno): con el deposito justo
 * en el limite de reserva, el chapoteo hace 0 -> 1/4 -> 0. El codigo viejo
 * despejaba la alarma con el primer 1/4 (sin histeresis) y ADEMAS borraba el
 * silencio del usuario, asi que el pitido volvia a las 5 min y podia estar
 * sonando toda la noche. Esta maquina separa cuatro cosas:
 *
 *   - el EPISODIO: entra con la condicion cruda sostenida 60 s y NO sale hasta
 *     que lleva 10 min sin cumplirse. Entre medias, un vaiven no cambia nada.
 *   - el ACUSE (silenciar): dura todo el episodio. Solo se borra cuando el
 *     episodio termina de verdad, no con un rebote.
 *   - la NOCHE: es una capa de salida. Apaga el pitido de esta alarma, pero no
 *     la alarma ni su aviso visual.
 *   - el PITIDO: 5 s cada 5 min mientras el episodio siga activo, no este
 *     acusado y no sea noche.
 *
 * La condicion es CRUDA: true = alarma (nivel 0, grises llenas). La salida del
 * episodio la decide el tiempo sin condicion, no un segundo umbral distinto. */

#include <stdbool.h>
#include <stdint.h>

/* Tiempos (los mismos para agua y grises; el sensor va en escalones). */
#define ALARMA_NIVEL_ENTRADA_MS (60u * 1000u)        /* 1 min para entrar */
#define ALARMA_NIVEL_SALIDA_MS  (10u * 60u * 1000u)  /* 10 min para salir */
#define ALARMA_NIVEL_PITIDO_MS  (5u * 60u * 1000u)   /* 5 s de pitido cada 5 min */

typedef struct {
    bool     activa;              /* el episodio esta en curso */
    bool     silenciada;          /* acuse del usuario, vigente en este episodio */
    uint32_t entrada_desde_ms;    /* cuando empezo la condicion cruda; 0 = no */
    uint32_t salida_desde_ms;     /* cuando dejo de cumplirse estando activa; 0 = no */
    uint32_t ultimo_pitido_ms;    /* para el intervalo de 5 min; 0 = no ha pitado */
} alarma_nivel_t;

void alarma_nivel_init(alarma_nivel_t *a);

/* Evalua la condicion cruda y actualiza el estado. Devuelve por los punteros:
 *  - activa: episodio en curso (la senal visual).
 *  - silenciada: acuse del usuario vigente.
 *  - pitido: hay que encolar un pitido AHORA (activa, sin acuse, de dia y con
 *    el intervalo de 5 min cumplido).
 * 'noche' es la capa de salida: con true no pita esta alarma (el aviso visual
 * sigue). Los punteros pueden ser NULL si no interesan. */
void alarma_nivel_eval(alarma_nivel_t *a, bool condicion, bool noche,
                       uint32_t ahora_ms, bool *activa, bool *silenciada,
                       bool *pitido);

/* Acuse del usuario. Solo tiene efecto si el episodio esta activo. */
void alarma_nivel_silenciar(alarma_nivel_t *a);

/* Boton de altavoz: alterna el acuse. Al volver a sonar, pita ya (no espera a
 * los 5 min). */
void alarma_nivel_alternar(alarma_nivel_t *a);

bool alarma_nivel_activa(const alarma_nivel_t *a);
bool alarma_nivel_silenciada(const alarma_nivel_t *a);
