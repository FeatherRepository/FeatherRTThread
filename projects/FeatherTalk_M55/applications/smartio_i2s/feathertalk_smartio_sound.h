#ifndef FEATHERTALK_SMARTIO_SOUND_H
#define FEATHERTALK_SMARTIO_SOUND_H

#include <rtthread.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Register the standard sound2 output backed by the SPI + Smart I/O I2S
 * controller. The device converts logical PCM to the controller's stream
 * format, so it accepts the same formats as sound0 and sound1. */
rt_err_t ft_smartio_sound_register(void);

#ifdef __cplusplus
}
#endif

#endif /* FEATHERTALK_SMARTIO_SOUND_H */
