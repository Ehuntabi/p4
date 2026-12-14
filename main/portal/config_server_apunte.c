/* config_server_apunte.c — APUNTAR A MANO un repostaje, una compra de bombona o
 * un cambio de bombona, desde el movil y SIN tocar la pantalla (11-dic-2026).
 *
 * PARA QUE. Dos casos que se dan de verdad en la autocaravana:
 *   1. El duenno se olvida de apuntarlo en su momento (el repostaje del viaje de
 *      la semana pasada, la bombona que compro de camino) y el cuaderno de la
 *      cabina solo sabe apuntar lo que pasa AHORA.
 *   2. El tactil de la P4 se rompe o se descalibra. Entonces Ajustes no se puede
 *      ni abrir, pero el portal sigue vivo: la P4 levanta su AP (P4Config) y
 *      sirve HTTP en cuanto arranca. Esta pagina es la unica via que NO depende
 *      del panel.
 *
 * DONDE VA. En el servidor PESADO (8081, ver PORTAL_HEAVY_BASE), como los .tar y
 * la OTA: esto escribe en la tarjeta (cerrojo del bus incluido) y el httpd es de
 * UNA sola tarea, asi que en el ligero dejaria mudo /api/state mientras dura. La
 * pagina se sirve desde el mismo puerto a proposito, para que el <form> pueda
 * llevar una accion relativa y dar con el POST correcto sin pensar en puertos.
 *
 * QUE SE ESCRIBE. Ni mas ni menos que lo que escribe un apunte de la cabina: la
 * hoja <tipo>s.csv y la linea del diario en /sdcard/vehiculo, y la copia en la
 * NVS. Eso es lo que hace que el apunte salga en el historico de la P4, en la
 * pestaña de Gastos de la app (que suma esos CSV) y viaje en la tarjeta dentro de
 * historicos.json. El trabajo fino se le pide a config_server_viaje.c
 * (apunte_manual_guardar), que es donde viven csv_por_tipo() y las marcas de
 * deshacer: aqui solo se valida el HTTP y se pinta la respuesta.
 *
 * SIN JAVASCRIPT A PROPOSITO. El formulario es un POST normal y el servidor
 * contesta la misma pagina con el resultado (banda verde o roja). Un movil con el
 * JS capado -- o un navegador de los de antes -- tiene que poder apuntar igual:
 * es justo la pantalla que se usa cuando algo esta roto. */
#include "config_server_internal.h"   /* REQUIRE_AUTH_PORTAL_O_ADMIN, html_escape */
#include "config_server_apunte.h"
#include "config_server_viaje.h"      /* apunte_manual_guardar: el CSV + la NVS */
#include "data/bombona_csv.h"         /* apunte_csv_hora: fecha local -> epoch */
#include "data/apunte_campos.h"       /* numero + topes, probados en host */

#include "esp_log.h"
#include "esp_attr.h"  /* EXT_RAM_BSS_ATTR: html solo-CPU en PSRAM */
#include "esp_timer.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>   /* isxdigit: decodificar el formulario */
#include <time.h>

static const char *TAG = "apunte";

/* El cuerpo de un POST a mano es un formulario de diez campos: 1 KB sobra. Con
 * tope, porque content_len lo pone el cliente y aqui no se reserva por lo que
 * diga un desconocido. */
#define APUNTE_BODY_MAX 1024

/* ── LO QUE LLEGA (formulario o JSON) ────────────────────────────────────────
 *
 * TODO SE LLEVA A TEXTO antes de validar, aunque la mitad de los campos sean
 * numeros. Dos motivos:
 *   - el formulario HTML manda texto y el JSON de curl puede mandar numero o
 *     texto ("importe": 104.12 o "importe": "104,12"); con una sola forma de
 *     entrar, la validacion es UNA y no hay dos caminos que se desincronicen;
 *   - un importe mal tecleado ("12,50,30", "1e9") se detecta al convertirlo y el
 *     aviso puede decir QUE campo y QUE traia, que es lo unico que le sirve al
 *     que tiene el movil delante. */
typedef struct {
    char tipo[24];
    char fecha[24];
    char importe[24];
    char litros[24];
    char km[24];
    char cuantas[16];
    char precio[24];
    char moneda[12];
} apunte_form_t;

/* Deja en 'out' solo letras, digitos y '_'. Se usa para devolver al usuario el
 * texto de un campo que no entendemos sin meter comillas ni etiquetas ni en el
 * JSON ni en el HTML (el valor lo teclea el cliente: es dato, no codigo). */
static void solo_clave(char *out, size_t n, const char *in)
{
    size_t k = 0;
    if (!n) return;
    for (const char *p = in; p && *p && k + 1 < n; p++) {
        const char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_') out[k++] = c;
    }
    out[k] = 0;
}

/* Texto a numero, SIN sorpresas: se acepta la coma decimal (es como se teclea en
 * España), los espacios de fuera se ignoran y NO valen "12abc", "inf" ni "nan"
 * -- strtod se traga estos dos ultimos y acabarian en el CSV como un importe
 * imposible que luego nadie sabe de donde sale. */
/* Un campo del formulario por su nombre. Devuelve false si ese campo no es de
 * los nuestros (p.ej. "volver"): se ignora a proposito. */
static bool campo_poner(apunte_form_t *f, const char *clave, const char *valor,
                        size_t vlen)
{
    struct { const char *nombre; char *dst; size_t cap; } mapa[] = {
        { "tipo",    f->tipo,    sizeof(f->tipo)    },
        { "fecha",   f->fecha,   sizeof(f->fecha)   },
        { "importe", f->importe, sizeof(f->importe) },
        { "litros",  f->litros,  sizeof(f->litros)  },
        { "km",      f->km,      sizeof(f->km)      },
        { "cuantas", f->cuantas, sizeof(f->cuantas) },
        { "precio",  f->precio,  sizeof(f->precio)  },
        { "moneda",  f->moneda,  sizeof(f->moneda)  },
    };
    for (size_t i = 0; i < sizeof(mapa) / sizeof(mapa[0]); i++) {
        if (strcmp(clave, mapa[i].nombre) != 0) continue;
        /* Se RECORTA en vez de rechazar: un campo larguisimo no puede tumbar el
         * apunte, y el validador de abajo lo rechaza igual si no cuadra. */
        const size_t n = vlen < mapa[i].cap - 1 ? vlen : mapa[i].cap - 1;
        memcpy(mapa[i].dst, valor, n);
        mapa[i].dst[n] = 0;
        return true;
    }
    return false;
}

/* Un valor de formulario, tal como lo manda el navegador: '+' es un espacio y
 * "%XX" un byte. Se decodifica EN SITIO, mismo criterio que url_decode de
 * config_server_viaje.c (un nombre con tildes tiene que sobrevivir). */
static void url_decodifica(char *s)
{
    char *d = s;
    for (const char *p = s; *p; p++) {
        if (*p == '+') {
            *d++ = ' ';
        } else if (*p == '%' && p[1] && p[2] &&
                   isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char hex[3] = { p[1], p[2], 0 };
            *d++ = (char)strtol(hex, NULL, 16);
            p += 2;
        } else {
            *d++ = *p;
        }
    }
    *d = 0;
}

/* application/x-www-form-urlencoded -> apunte_form_t. */
static void form_de_urlencoded(const char *body, apunte_form_t *f)
{
    const char *p = body;
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t len = amp ? (size_t)(amp - p) : strlen(p);
        if (len >= 192) len = 191;
        char par[192];
        memcpy(par, p, len);
        par[len] = 0;
        char *eq = strchr(par, '=');
        if (eq) {
            *eq = 0;
            url_decodifica(par);          /* la clave, por si acaso */
            /* El valor se decodifica DESPUES de partir: un %26 dentro del valor
             * no puede abrir un campo nuevo. */
            char *val = eq + 1;
            const size_t vlen = strlen(val);
            char *copia = malloc(vlen + 1);
            if (copia) {
                memcpy(copia, val, vlen + 1);
                url_decodifica(copia);
                campo_poner(f, par, copia, strlen(copia));
                free(copia);
            }
        }
        p = amp ? amp + 1 : NULL;
    }
}

/* Un valor de cJSON, a texto: asi el POST admite las dos formas sin tener dos
 * validadores. {"importe":104.12} y {"importe":"104,12"} son el mismo apunte. */
static void valor_a_texto(const cJSON *v, char *out, size_t n)
{
    if (n) out[0] = 0;
    if (!v) return;
    if (cJSON_IsString(v) && v->valuestring)
        snprintf(out, n, "%s", v->valuestring);
    else if (cJSON_IsNumber(v))
        snprintf(out, n, "%.10g", v->valuedouble);   /* %.10g: el mismo criterio
                                                      * con el que csv_texto()
                                                      * escribe los numeros */
    else if (cJSON_IsBool(v))
        snprintf(out, n, "%d", cJSON_IsTrue(v) ? 1 : 0);
}

/* application/json -> apunte_form_t. */
static void form_de_json(const cJSON *j, apunte_form_t *f)
{
    valor_a_texto(cJSON_GetObjectItemCaseSensitive(j, "tipo"),    f->tipo,    sizeof(f->tipo));
    valor_a_texto(cJSON_GetObjectItemCaseSensitive(j, "fecha"),   f->fecha,   sizeof(f->fecha));
    valor_a_texto(cJSON_GetObjectItemCaseSensitive(j, "importe"), f->importe, sizeof(f->importe));
    valor_a_texto(cJSON_GetObjectItemCaseSensitive(j, "litros"),  f->litros,  sizeof(f->litros));
    valor_a_texto(cJSON_GetObjectItemCaseSensitive(j, "km"),      f->km,      sizeof(f->km));
    valor_a_texto(cJSON_GetObjectItemCaseSensitive(j, "cuantas"), f->cuantas, sizeof(f->cuantas));
    valor_a_texto(cJSON_GetObjectItemCaseSensitive(j, "precio"),  f->precio,  sizeof(f->precio));
    /* "moneda" se acepta tambien con el nombre largo de los CSV viejos: es lo
     * unico que elige NOMBRE de columna en la NVS y en el JSON, no se puede
     * perder por una errata del cliente. */
    char tmp[16] = "";
    valor_a_texto(cJSON_GetObjectItemCaseSensitive(j, "moneda"), tmp, sizeof tmp);
    if (!tmp[0])
        valor_a_texto(cJSON_GetObjectItemCaseSensitive(j, "moneda_iso"), tmp, sizeof tmp);
    snprintf(f->moneda, sizeof(f->moneda), "%s", tmp);
}

/* ── VALIDACION ─────────────────────────────────────────────────────────────
 * Devuelve 200 si el pedido esta bien; si no, el codigo HTTP que toca y el
 * motivo en 'error' (castellano, para el que esta delante del movil). */
static int validar(const apunte_form_t *f, apunte_manual_tipo_t *tipo,
                   apunte_manual_datos_t *d, char *error, size_t nerror)
{
    memset(d, 0, sizeof *d);

    /* 1) El tipo. Los tres nombres son los MISMOS que viajan en
     * historicos.json (ver historicos_borrados.h): un apunte se llama igual en
     * la tarjeta, en la NVS y aqui. */
    if (!f->tipo[0]) {
        snprintf(error, nerror,
                 "falta el tipo: repostaje, bombona_compra o bombona_cambio");
        return 400;
    }
    if      (!strcmp(f->tipo, "repostaje"))      *tipo = APUNTE_MANUAL_REPOSTAJE;
    else if (!strcmp(f->tipo, "bombona_compra")) *tipo = APUNTE_MANUAL_BOMBONA_COMPRA;
    else if (!strcmp(f->tipo, "bombona_cambio")) *tipo = APUNTE_MANUAL_BOMBONA_CAMBIO;
    else {
        char clave[24];
        solo_clave(clave, sizeof clave, f->tipo);
        snprintf(error, nerror,
                 "tipo desconocido ('%s'): vale repostaje, bombona_compra o "
                 "bombona_cambio", clave);
        return 400;
    }

    /* 2) La fecha, que es la de ENTONCES (hora local, como la de los CSV). El
     * <input type='datetime-local'> del movil la manda como
     * "2026-12-06T16:38:07", con una T en medio: se cambia por un espacio y ya
     * es el formato de siempre, el que entiende apunte_csv_hora() y el que acaba
     * en el CSV. Sin segundos tambien vale (cinco numeros). */
    if (!f->fecha[0]) {
        snprintf(error, nerror, "falta la fecha y hora del apunte");
        return 400;
    }
    char fecha[24];
    snprintf(fecha, sizeof fecha, "%s", f->fecha);
    for (char *p = fecha; *p; p++) if (*p == 'T' || *p == 't') *p = ' ';
    uint32_t epoch = 0;
    if (!apunte_csv_hora(fecha, &epoch)) {
        snprintf(error, nerror,
                 "la fecha no vale: se espera AAAA-MM-DD HH:MM:SS en hora local "
                 "(por ejemplo 2026-12-06 16:38:07)");
        return 400;
    }
    /* Del futuro NO se apunta, pero eso solo se puede juzgar si el reloj de la P4
     * vale: sin GPS ni RTC la placa arranca en 1970 y entonces CUALQUIER fecha
     * seria "el futuro" -- y este apunte a mano es justo el que se teclea con el
     * reloj de la P4 como el que este. Un dia de margen por si va algo por
     * detras. */
    const long long ahora = (long long)time(NULL);
    if (ahora > 1577836800LL /* 2020: el reloj de la P4 dice algo creible */ &&
        (long long)epoch > ahora + 86400LL) {
        char hoy[24] = "";
        struct tm tm_l;
        const time_t t_ahora = (time_t)ahora;
        if (localtime_r(&t_ahora, &tm_l))
            strftime(hoy, sizeof hoy, "%Y-%m-%d %H:%M", &tm_l);
        snprintf(error, nerror,
                 "la fecha esta en el futuro: la P4 va por el %s, y un apunte no "
                 "se puede apuntar antes de que pase", hoy[0] ? hoy : "presente");
        return 400;
    }
    /* Y por abajo: antes de 2020 no hay nada que apuntar, y ademas la NVS lo
     * rechazaria sin decirlo (el CSV se quedaria escrito y el apunte no
     * saldria en el historico). Mejor un 400 claro que un 200 mentiroso. */
    if (!apunte_fecha_creible(epoch)) {
        snprintf(error, nerror,
                 "esa fecha es demasiado antigua: el historico empieza en 2020");
        return 400;
    }
    d->epoch = epoch;

    /* 3) Los numeros de cada tipo. */
    if (*tipo == APUNTE_MANUAL_REPOSTAJE) {
        if (!f->importe[0]) {
            snprintf(error, nerror, "falta el importe del repostaje");
            return 400;
        }
        if (!apunte_numero(f->importe, &d->importe) ||
            !apunte_campo_vale(APUNTE_CAMPO_IMPORTE, d->importe)) {
            snprintf(error, nerror,
                     "el importe no vale ('%.20s'): un numero mayor que 0, con "
                     "punto decimal (104.12)", f->importe);
            return 400;
        }
        /* Litros y kilometros son OPCIONALES: un repostaje del que solo se sabe
         * lo que costo sigue siendo un gasto que hay que apuntar. */
        if (f->litros[0]) {
            if (!apunte_numero(f->litros, &d->litros) ||
                !apunte_campo_vale(APUNTE_CAMPO_LITROS, d->litros)) {
                snprintf(error, nerror, "los litros no valen ('%.20s')", f->litros);
                return 400;
            }
        }
        if (f->km[0]) {
            if (!apunte_numero(f->km, &d->km) ||
                !apunte_campo_vale(APUNTE_CAMPO_KM, d->km)) {
                snprintf(error, nerror, "los kilometros no valen ('%.20s')", f->km);
                return 400;
            }
        }
    } else if (*tipo == APUNTE_MANUAL_BOMBONA_COMPRA) {
        if (!f->precio[0]) {
            snprintf(error, nerror, "falta el precio de la bombona");
            return 400;
        }
        if (!apunte_numero(f->precio, &d->precio) ||
            !apunte_campo_vale(APUNTE_CAMPO_PRECIO, d->precio)) {
            snprintf(error, nerror,
                     "el precio no vale ('%.20s'): un numero mayor que 0, con "
                     "punto decimal (19.90)", f->precio);
            return 400;
        }
        d->cuantas = 1;   /* el mismo defecto que la cabina y que los CSV viejos */
        if (f->cuantas[0]) {
            double c = 0.0;
            if (!apunte_numero(f->cuantas, &c) ||
                !apunte_campo_vale(APUNTE_CAMPO_CUANTAS, c)) {
                snprintf(error, nerror,
                         "cuantas tiene que ser un numero entero de 1 a 99 ('%.20s')",
                         f->cuantas);
                return 400;
            }
            d->cuantas = (unsigned)(c + 0.5);
        }
    }
    /* bombona_cambio no lleva importes ni cantidades: un cambio es solo una
     * fecha, y su CSV lo dice (fecha_hora,dias_de_la_anterior). */

    /* 4) La moneda. Por defecto EUR; si viene, solo letras y digitos y en
     * mayusculas: la NVS y el CSV guardan "EUR", no "eur" ni "E.U.R.", y la
     * columna tiene que ser la misma en todas las filas. */
    snprintf(d->moneda, sizeof d->moneda, "EUR");
    if (f->moneda[0]) {
        char m[8] = "";
        size_t k = 0;
        for (const char *p = f->moneda; *p && k < sizeof m - 1; p++) {
            char c = *p;
            if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
            if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) m[k++] = c;
        }
        m[k] = 0;
        if (m[0]) snprintf(d->moneda, sizeof d->moneda, "%s", m);
    }
    return 200;
}

/* ── RESPUESTAS ─────────────────────────────────────────────────────────────*/

/* Texto que se puede devolver dentro del HTML sin miedo: si algun mensaje lleva
 * un trozo de lo que tecleo el cliente (el importe que no vale, el tipo que no
 * conocemos), se escapa. Cualquiera con la clave del portal puede mandar lo que
 * quiera, y devolverlo tal cual seria dejarle escribir en la pagina. */
static const char *escapa(const char *in, char *out, size_t n)
{
    html_escape(in ? in : "", out, n);
    return out;
}

/* Lo mismo para el JSON: lo que rompe una cadena JSON es la comilla y la barra
 * (y los controles). NO se usa html_escape aqui: la app enseñaria "&#39;" donde
 * hay un apostrofo, que es un mensaje roto. */
static const char *escapa_json(const char *in, char *out, size_t n)
{
    size_t k = 0;
    if (!n) return out;
    for (const char *p = in ? in : ""; *p && k + 2 < n; p++) {
        const unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            out[k++] = '\\';
            out[k++] = (char)c;
        } else if (c == '\n') {
            out[k++] = '\\'; out[k++] = 'n';
        } else if (c < 0x20) {
            continue;               /* un control no pinta nada en un mensaje */
        } else {
            out[k++] = (char)c;
        }
    }
    out[k] = 0;
    return out;
}

/* Todo lo que no cambia de la pagina: de la cabecera HTML al principio del
 * <form>. Va en un solo literal para no tener que escapar los '%' del CSS. */
static const char PAGINA_ARRIBA[] =
    "<!DOCTYPE html><html lang='es'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Apuntar a mano</title><style>"
    "body{background:#06080C;color:#fff;font-family:system-ui,sans-serif;margin:0;padding:16px}"
    "h1{color:#FF9800;font-size:20px;margin:0 0 6px}"
    "nav{margin-bottom:14px;display:flex;gap:10px;flex-wrap:wrap}"
    "nav a{color:#4FC3F7;text-decoration:none;padding:6px 12px;border:1px solid #2D3340;"
    "border-radius:8px;font-size:14px}"
    ".ayuda{color:#8A93A6;font-size:13px;margin:0 0 16px;max-width:440px}"
    "form{max-width:440px}"
    "label{display:block;font-size:14px;color:#8A93A6;margin:14px 0 4px}"
    "input,select{width:100%;box-sizing:border-box;padding:12px;font-size:16px;color:#fff;"
    "background:#141821;border:1px solid #2D3340;border-radius:10px}"
    "button{width:100%;margin-top:20px;padding:16px;font-size:18px;background:#141821;"
    "color:#fff;border:2px solid #2D3340;border-radius:12px}"
    "button:active{background:#2D3340}"
    ".aviso{padding:12px;border-radius:10px;margin:0 0 14px;font-size:15px;max-width:440px}"
    ".ok{border:2px solid #00C851}.mal{border:2px solid #FF4444}"
    "</style></head><body>"
    "<nav>"
      "<a href='http://192.168.4.1/dashboard'>Dashboard</a>"
      "<a href='http://192.168.4.1/data'>Logs</a>"
    "</nav>"
    "<h1>Apuntar a mano</h1>"
    "<p class='ayuda'>Para cuando se olvido apuntarlo en su momento o el tactil no "
    "responde. El apunte va al historico del vehiculo y a la tarjeta, igual que uno "
    "de la cabina: sale en la pestaña de Gastos y viaja al cambiar la tarjeta.</p>";

/* La pagina entera, con la banda de resultado (si la hay) y los campos ya
 * rellenos con lo que se mando, para corregir sin volver a teclearlo todo. */
static esp_err_t pagina(httpd_req_t *req, int codigo, const char *aviso,
                        const apunte_form_t *f)
{
    /* Estatica y no de pila: la tarea del httpd pesado tiene 16 KB y esta
     * pagina es la unica respuesta del portal que se compone a trozos. El httpd
     * pesado es de una sola tarea, asi que no hay carrera (mismo criterio que
     * los buffers estaticos de las paginas de charts). En PSRAM (14-dic-2026):
     * solo la lee el handler; httpd_resp_sendstr la copia a la red antes de
     * volver, sin DMA directo sobre este buffer. */
    static EXT_RAM_BSS_ATTR char html[6144];
    const size_t cap = sizeof html;
    size_t o = 0;

    #define AP(...) do {                                                      \
        if (o + 1 < cap) {                                                     \
            const int _r = snprintf(html + o, cap - o, __VA_ARGS__);            \
            if (_r > 0) {                                                      \
                const size_t _n = (size_t)_r;                                  \
                o += (_n < cap - o) ? _n : (cap - o - 1);                      \
            }                                                                  \
        }                                                                      \
    } while (0)

    html[0] = 0;
    AP("%s", PAGINA_ARRIBA);
    if (aviso && aviso[0]) {
        char aviso_esc[512];
        AP("<div class='aviso %s'>%s</div>", codigo == 200 ? "ok" : "mal",
           escapa(aviso, aviso_esc, sizeof aviso_esc));
    }

    /* Valores por defecto: la fecha de AHORA (es lo que se quiere el 90% de las
     * veces; cuando no, se cambia) y la moneda de la autocaravana. Con 'f' (el
     * POST que volvio con un error) se conserva lo que se tecleo. */
    char fecha_def[32] = "";
    char importe[48] = "", litros[48] = "", km[48] = "", cuantas[32] = "",
         precio[48] = "", moneda[32] = "EUR";
    {
        struct tm tm_l;
        const time_t ahora = time(NULL);
        if (localtime_r(&ahora, &tm_l))
            strftime(fecha_def, sizeof fecha_def, "%Y-%m-%dT%H:%M:%S", &tm_l);
    }
    if (f) {
        /* La fecha se devuelve en el formato del <input> (con T): asi el movil la
         * pinta en su selector en vez de darla por vacia. */
        if (f->fecha[0]) {
            snprintf(fecha_def, sizeof fecha_def, "%s", f->fecha);
            for (char *q = fecha_def; *q; q++) if (*q == ' ') *q = 'T';
        }
        html_escape(f->importe, importe, sizeof importe);
        html_escape(f->litros,  litros,  sizeof litros);
        html_escape(f->km,      km,      sizeof km);
        html_escape(f->cuantas, cuantas, sizeof cuantas);
        html_escape(f->precio,  precio,  sizeof precio);
        if (f->moneda[0]) html_escape(f->moneda, moneda, sizeof moneda);
    }
    char fecha_esc[48];
    html_escape(fecha_def, fecha_esc, sizeof fecha_esc);

    const char *sel_repo = "selected", *sel_comp = "", *sel_camb = "";
    if (f && !strcmp(f->tipo, "bombona_compra"))      { sel_repo = ""; sel_comp = "selected"; }
    else if (f && !strcmp(f->tipo, "bombona_cambio")) { sel_repo = ""; sel_camb = "selected"; }

    AP("<form method='post' action='/api/apunte/manual'>"
       /* 'volver': esta pagina pide el resultado en HTML. Un POST sin este campo
        * (curl, la app) contesta JSON. */
       "<input type='hidden' name='volver' value='1'>"
       "<label for='tipo'>Que se apunta</label>"
       "<select id='tipo' name='tipo'>"
       "<option value='repostaje' %s>Repostaje</option>"
       "<option value='bombona_compra' %s>Compra de bombona</option>"
       "<option value='bombona_cambio' %s>Cambio de bombona</option>"
       "</select>"
       "<label for='fecha'>Fecha y hora (la de entonces, hora local)</label>"
       "<input type='datetime-local' id='fecha' name='fecha' step='1' value='%s'>"
       "<label for='importe'>Importe (repostaje)</label>"
       "<input type='text' inputmode='decimal' id='importe' name='importe' value='%s'>"
       "<label for='litros'>Litros (repostaje, opcional)</label>"
       "<input type='text' inputmode='decimal' id='litros' name='litros' value='%s'>"
       "<label for='km'>Cuentakilometros (repostaje, opcional)</label>"
       "<input type='text' inputmode='numeric' id='km' name='km' value='%s'>"
       "<label for='cuantas'>Cuantas bombonas (compra, 1 si se deja vacio)</label>"
       "<input type='text' inputmode='numeric' id='cuantas' name='cuantas' value='%s'>"
       "<label for='precio'>Precio (compra de bombona)</label>"
       "<input type='text' inputmode='decimal' id='precio' name='precio' value='%s'>"
       "<label for='moneda'>Moneda</label>"
       "<input type='text' id='moneda' name='moneda' value='%s'>"
       "<button type='submit'>APUNTAR</button>"
       "</form></body></html>",
       sel_repo, sel_comp, sel_camb, fecha_esc, importe, litros, km, cuantas,
       precio, moneda);
    #undef AP

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_status(req, codigo == 200 ? "200 OK"
                            : codigo == 400 ? "400 Bad Request"
                            : codigo == 409 ? "409 Conflict"
                            : codigo == 413 ? "413 Payload Too Large"
                            : codigo == 408 ? "408 Request Timeout"
                            : "507 Insufficient Storage");
    return httpd_resp_sendstr(req, html);
}

/* El JSON de respuesta, con los mismos campos siempre para que la app no tenga
 * que adivinar: ok + tipo/epoch/cuando si entro, o ok:false + error si no. */
static esp_err_t responder_json(httpd_req_t *req, int codigo,
                                const apunte_form_t *f,
                                const apunte_manual_datos_t *d, const char *error,
                                const char *aviso)
{
    char cuerpo[512];
    if (codigo == 200) {
        char cuando[24] = "";
        char tipo_esc[48];
        struct tm tm_l;
        const time_t t = (time_t)d->epoch;
        if (localtime_r(&t, &tm_l))
            strftime(cuando, sizeof cuando, "%Y-%m-%d %H:%M:%S", &tm_l);
        /* 'aviso': el apunte esta guardado pero la tarjeta no lo ha cogido (SD
         * en error). La app lo enseña; sin el, el movil diria que todo fue bien
         * y el CSV se quedaria sin la fila sin que nadie lo supiera. */
        if (aviso && aviso[0]) {
            char aviso_esc[192];
            snprintf(cuerpo, sizeof cuerpo,
                     "{\"ok\":true,\"tipo\":\"%s\",\"epoch\":%lu,\"cuando\":\"%s\","
                     "\"aviso\":\"%s\"}",
                     escapa_json(f->tipo, tipo_esc, sizeof tipo_esc),
                     (unsigned long)d->epoch, cuando,
                     escapa_json(aviso, aviso_esc, sizeof aviso_esc));
        } else {
            snprintf(cuerpo, sizeof cuerpo,
                     "{\"ok\":true,\"tipo\":\"%s\",\"epoch\":%lu,\"cuando\":\"%s\"}",
                     escapa_json(f->tipo, tipo_esc, sizeof tipo_esc),
                     (unsigned long)d->epoch, cuando);
        }
    } else {
        char error_esc[384];
        snprintf(cuerpo, sizeof cuerpo, "{\"ok\":false,\"error\":\"%s\"}",
                 escapa_json(error, error_esc, sizeof error_esc));
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_status(req, codigo == 200 ? "200 OK"
                            : codigo == 400 ? "400 Bad Request"
                            : codigo == 409 ? "409 Conflict"
                            : codigo == 413 ? "413 Payload Too Large"
                            : codigo == 408 ? "408 Request Timeout"
                            : "507 Insufficient Storage");
    return httpd_resp_sendstr(req, cuerpo);
}

/* Lee el cuerpo del POST, con tope y con plazo. El httpd del portal es de UNA
 * tarea: un cliente que anuncia content_len y luego gotea (o se queda callado)
 * dejaria el portal mudo, y ese portal es justo el que se usa cuando el tactil
 * esta roto. Mismo patron que /api/viaje. Devuelve los bytes leidos, -1 si no
 * cabe (413) o -2 si se corto (408). */
static int leer_cuerpo(httpd_req_t *req, char *buf, size_t cap)
{
    const int total = (int)req->content_len;
    if (total <= 0) { buf[0] = 0; return 0; }
    if ((size_t)total >= cap) return -1;
    const int64_t plazo_us = 5LL * 1000000LL;
    const int64_t t0 = esp_timer_get_time();
    int got = 0, esperas = 0;
    while (got < total) {
        if (esp_timer_get_time() - t0 > plazo_us) return -2;
        const int r = httpd_req_recv(req, buf + got, total - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++esperas <= 3) continue;
        if (r <= 0) return -2;
        esperas = 0;
        got += r;
    }
    buf[got] = 0;
    return got;
}

esp_err_t handle_api_apunte_manual_get(httpd_req_t *req)
{
    /* La misma clave que el resto del portal (abierto o administracion): apuntar
     * un gasto es ESCRIBIR datos, no entregarlos, asi que no sube de nivel. */
    REQUIRE_AUTH_PORTAL_O_ADMIN(req);
    ESP_LOGI(TAG, "pagina de apunte a mano servida");
    return pagina(req, 200, NULL, NULL);
}

esp_err_t handle_api_apunte_manual_post(httpd_req_t *req)
{
    REQUIRE_AUTH_PORTAL_O_ADMIN(req);

    /* Estatica: la pila del httpd es de 20 KB (ver arranca_pesado) y el cuerpo
     * cabe de sobra en 1 KB. */
    static char body[APUNTE_BODY_MAX];
    apunte_form_t vacio;
    apunte_manual_datos_t d_vacio;
    memset(&vacio, 0, sizeof vacio);
    memset(&d_vacio, 0, sizeof d_vacio);

    const int leido = leer_cuerpo(req, body, sizeof body);
    if (leido < 0) {
        const int codigo = (leido == -1) ? 413 : 408;
        const char *motivo = (leido == -1) ? "el cuerpo del POST es demasiado grande"
                                           : "no se ha podido leer el cuerpo del POST";
        ESP_LOGW(TAG, "apunte a mano RECHAZADO (%d): %s", codigo, motivo);
        return responder_json(req, codigo, &vacio, &d_vacio, motivo, NULL);
    }

    apunte_form_t f;
    memset(&f, 0, sizeof f);
    bool pide_html = false;

    /* ¿JSON o formulario? Se mira el PRIMER caracter util en vez de la cabecera
     * Content-Type: un `curl --data` manda urlencoded sin decirselo y el
     * navegador manda siempre la cabecera, asi que asi valen los dos sin obligar
     * a nadie a acertar con el tipo MIME. */
    const char *p = body;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p == '{') {
        cJSON *j = cJSON_Parse(body);
        if (!j)
            return responder_json(req, 400, &vacio, &d_vacio, "el JSON no se entiende", NULL);
        form_de_json(j, &f);
        const cJSON *jvolver = cJSON_GetObjectItemCaseSensitive(j, "volver");
        pide_html = cJSON_IsTrue(jvolver) ||
                    (cJSON_IsNumber(jvolver) && jvolver->valuedouble != 0.0);
        cJSON_Delete(j);
    } else {
        form_de_urlencoded(body, &f);
        /* 'volver=1': lo pone el formulario de la pagina. Si viene, la respuesta
         * es la pagina con el resultado; si no, JSON. */
        pide_html = (strstr(body, "volver=1") != NULL);
    }

    apunte_manual_tipo_t tipo = APUNTE_MANUAL_REPOSTAJE;
    apunte_manual_datos_t d;
    char error[192] = "";
    int codigo = validar(&f, &tipo, &d, error, sizeof error);
    /* Fuera del if: la respuesta (banda o JSON) necesita el aviso de "la tarjeta
     * no lo ha cogido" cuando el guardado fue bien. */
    char motivo[160] = "";

    if (codigo == 200) {
        const esp_err_t e = apunte_manual_guardar(tipo, &d, motivo, sizeof motivo);
        if (e == ESP_OK) {
            ESP_LOGI(TAG, "apunte '%s' a mano GUARDADO (epoch %lu)",
                     f.tipo, (unsigned long)d.epoch);
        } else {
            codigo = (e == ESP_ERR_INVALID_STATE) ? 409
                   : (e == ESP_ERR_INVALID_ARG)   ? 400
                                                  : 507;
            snprintf(error, sizeof error, "%s",
                     motivo[0] ? motivo : "no se ha podido apuntar");
            ESP_LOGW(TAG, "apunte '%s' a mano RECHAZADO (%d): %s",
                     f.tipo, codigo, error);
        }
    } else {
        ESP_LOGW(TAG, "apunte a mano RECHAZADO (%d): %s", codigo, error);
    }

    if (codigo == 200 && pide_html) {
        /* La banda se dice con el nombre de la pantalla, no con el de la API: el
         * que lee esto es el duenno. */
        char banda[256];
        char cuando[24] = "";
        struct tm tm_l;
        const time_t t = (time_t)d.epoch;
        if (localtime_r(&t, &tm_l))
            strftime(cuando, sizeof cuando, "%d/%m/%Y %H:%M", &tm_l);
        const char *nombre = tipo == APUNTE_MANUAL_REPOSTAJE      ? "Repostaje"
                           : tipo == APUNTE_MANUAL_BOMBONA_COMPRA ? "Compra de bombona"
                                                                  : "Cambio de bombona";
        snprintf(banda, sizeof banda,
                 motivo[0] ? "Apuntado: %s del %s. Queda en el historico de la placa, "
                             "pero la TARJETA no lo ha cogido (esta en error o llena)."
                           : "Apuntado: %s del %s. Ya esta en la tarjeta y en el historico.",
                 nombre, cuando);
        return pagina(req, 200, banda, &f);
    }
    if (codigo == 200) return responder_json(req, 200, &f, &d, NULL, motivo);
    if (pide_html)     return pagina(req, codigo, error, &f);
    return responder_json(req, codigo, &f, &d, error, NULL);
}
