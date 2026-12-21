/* senso4s.c — ver senso4s.h */
#include "senso4s.h"
#include <string.h>

static bool mac_coincide(const uint8_t mac[6], const uint8_t addr[6])
{
    if (memcmp(mac, addr, 6) == 0) return true;
    for (int i = 0; i < 6; i++) {
        if (mac[i] != addr[5 - i]) return false;
    }
    return true;
}

static bool nivel_valido(uint8_t b)
{
    return b <= 100 || (b >= 0xF1 && b <= 0xF7) ||
           b == SENSO4S_ERROR_SETUP || b == SENSO4S_ERROR_BATERIA ||
           b == SENSO4S_ERROR_SIN_CAL;
}

/* El company ID 0x0059 es el de Nordic y lo usan mas productos: si el anuncio
 * no trae nombre SENSO4S, solo se acepta si TODOS los campos cuadran. */
static bool parece_senso4s(const uint8_t *d, size_t len, const uint8_t addr[6])
{
    if (len != 12) return false;
    const uint8_t modo = d[0] & 0x0F;
    if (modo < 1 || modo > 5) return false;
    if (!nivel_valido(d[1])) return false;
    if (d[4] > 100) return false;
    return mac_coincide(d + 6, addr);
}

bool senso4s_parse_adv(uint16_t company_id, const uint8_t *data, size_t len,
                       const uint8_t addr[6], senso4s_adv_t *out)
{
    if (!data || !out) return false;
    if (company_id != SENSO4S_COMPANY_ID &&
        company_id != SENSO4S_COMPANY_ID_LEGACY) return false;
    if (len < 12) return false;
    if (company_id == SENSO4S_COMPANY_ID_LEGACY &&
        !parece_senso4s(data, len, addr)) return false;

    memset(out, 0, sizeof(*out));
    out->level_pct = -1;

    const uint8_t flags = data[0];
    const uint8_t nivel = data[1];
    const uint8_t bateria = data[4];

    out->is_plus = (flags >> 4) < 0x8;
    uint8_t modo = flags & 0x0F;
    if (modo < 1 || modo > 5) modo = 5;
    if (!out->is_plus && modo == 3) modo = 5;   /* caravana solo en Plus */
    out->usage_mode = modo;
    out->anomalies = out->is_plus ? (uint8_t)((flags >> 4) & 0x07) : 0;
    out->battery_pct = bateria > 100 ? 100 : bateria;
    memcpy(out->mac, data + 6, 6);

    if (nivel <= 100) {
        out->level_pct = nivel;
    } else if (nivel == SENSO4S_ERROR_SIN_CAL) {
        out->error_code = SENSO4S_ERROR_SIN_CAL;
    } else if (nivel == SENSO4S_ERROR_SETUP) {
        out->error_code = SENSO4S_ERROR_SETUP;
    } else if (nivel == SENSO4S_ERROR_BATERIA) {
        out->error_code = SENSO4S_ERROR_BATERIA;
    } else if (nivel >= 0xF1 && nivel <= 0xF7) {
        out->anomalies |= (uint8_t)((nivel - 0xF0) & 0x07);
    }
    return true;
}
