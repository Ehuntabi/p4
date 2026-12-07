#include "cam_ganancia.h"

#include <string.h>
#include <sys/ioctl.h>
#include "linux/videodev2.h"

int cam_ganancia_indice(int fd)
{
    /* VIDIOC_G_EXT_CTRLS (esp_video no implementa VIDIOC_G_CTRL). Para
     * V4L2_CID_GAIN, que el OV02C10 declara como NUMBER/ENUMERATION, esp_video
     * escribe el valor en ctrl.value y NO usa el puntero: p_u8 y value son la
     * MISMA union (esp_video_cam.c, get_opt_value_desc() -> "*buf_ptr =
     * &ctrl->value"). Por eso aqui NO se usa el puntero p_u8: con el, el driver
     * escribia dentro del struct local y idx se quedaba en -1 siempre, con lo
     * que el gate de noche nunca leia la ganancia (A1-N1, 07-dic-2026). */
    struct v4l2_ext_control ctrl = {
        .id   = V4L2_CID_GAIN,
        .size = sizeof(ctrl.value),
    };
    struct v4l2_ext_controls ctrls = {
        .ctrl_class = V4L2_CID_USER_CLASS,
        .count      = 1,
        .controls   = &ctrl,
    };
    if (ioctl(fd, VIDIOC_G_EXT_CTRLS, &ctrls) != 0) return -1;
    return (int)ctrl.value;
}
