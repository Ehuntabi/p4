/* test_cam_ganancia.c — la lectura de V4L2_CID_GAIN con un doble de ioctl.
 *
 * El fallo del 07-dic-2026 (A1-N1): cam_ganancia_indice() pedia el control con
 * .p_u8 = &idx, pero esp_video escribe el valor en ctrl.value (la MISMA union)
 * y NO usa el puntero. El ioctl "acertaba", idx se quedaba en -1 y el gate de
 * noche no existia; este caso no lo veia ningun grep porque el codigo parecia
 * correcto. El doble imita al driver: rellena ctrl.value y exige que se lea
 * 150. */
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/videodev2.h>

#include "../components/camera/cam_ganancia.h"

static int  s_ganancia = 150;
static bool s_falla    = false;
static int  s_llamadas = 0;

/* Doble de ioctl: solo entiende VIDIOC_G_EXT_CTRLS con V4L2_CID_GAIN y deja
 * el valor donde lo deja esp_video_cam.c, en ctrl.value. */
int ioctl(int fd, unsigned long req, ...)
{
    (void)fd;
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    s_llamadas++;
    if (s_falla || req != VIDIOC_G_EXT_CTRLS || !arg) return -1;
    struct v4l2_ext_controls *ctrls = (struct v4l2_ext_controls *)arg;
    if (ctrls->count != 1 || !ctrls->controls) return -1;
    struct v4l2_ext_control *c = &ctrls->controls[0];
    if (c->id != V4L2_CID_GAIN) return -1;
    c->value = s_ganancia;
    return 0;
}

static int fallos = 0;

static void comprueba(const char *que, int obtenido, int esperado)
{
    if (obtenido != esperado) {
        printf("  FALLO %s: %d (se esperaba %d)\n", que, obtenido, esperado);
        fallos++;
    }
}

int main(void)
{
    /* El caso del fallo: el driver contesta en la union y hay que leerla. */
    s_ganancia = 150;
    comprueba("ganancia 150 (union value, no p_u8)", cam_ganancia_indice(0), 150);
    comprueba("una sola llamada a ioctl", s_llamadas, 1);

    /* Los extremos del menu 0..191 y el 0 no se confunden con "no hay dato". */
    s_ganancia = 0;
    comprueba("ganancia 0", cam_ganancia_indice(0), 0);
    s_ganancia = 191;
    comprueba("ganancia 191", cam_ganancia_indice(0), 191);

    /* Si el driver no lo expone, -1: el gate queda desactivado y se sigue. */
    s_falla = true;
    comprueba("ioctl que falla -> -1", cam_ganancia_indice(0), -1);

    if (fallos) {
        printf("test_cam_ganancia: %d FALLO(S)\n", fallos);
        return 1;
    }
    printf("test_cam_ganancia: OK (la ganancia se lee de ctrl.value; fallo -> -1)\n");
    return 0;
}
