/*
 * FeatherTalk SoC-native SPI-to-I2S controller (Smart I/O route).
 *
 * Implements the same technique as Infineon's official
 * mtb-example-psoc-edge-smartio-i2s example, targeted at the same
 * KIT_PSE84_EVAL_EPC2 kit:
 *
 *   - an SCB in SPI master mode acts purely as a serializer. It shifts the
 *     audio samples out on MOSI and produces the bit clock on SCLK.
 *   - the port 11 Smart I/O instance observes the SPI SCLK/MOSI/SS through its
 *     chip terminals and rewrites the timing:
 *       * the Data Unit counts SCK cycles and a LUT toggles the WS output
 *         every 32 SCK cycles, so WS follows the I2S channel boundary,
 *       * another LUT delays the MOSI line by one SCK edge so the data bit
 *         lands at the correct position inside the I2S frame.
 *   - MCLK is not produced by Smart I/O. A TCPWM counter drives it through
 *     line_compl, which is the extra clock wire that has to be flown.
 *
 * The SPI data width is limited to 16 bits, and the I2S channel length is
 * 32 bits, so every I2S channel is written to the SPI FIFO as two words:
 * the upper half of the channel followed by the lower half. The 16 bit
 * sample is placed in the upper half, so a codec in 32 bit I2S mode gets the
 * original full scale value.
 */
#ifndef FEATHERTALK_SMARTIO_I2S_H
#define FEATHERTALK_SMARTIO_I2S_H

#include <rtthread.h>

#ifdef __cplusplus
extern "C" {
#endif

/* I2S channel length is fixed at 32 bits in this implementation. */
#define FT_SMARTIO_I2S_CHANNEL_LENGTH   32U
#define FT_SMARTIO_I2S_CHANNEL_BITS     16U
/* Number of SCK cycles after which WS toggles. */
#define FT_SMARTIO_I2S_WS_PERIOD        32U
#define FT_SMARTIO_I2S_SPI_FIFO_DEPTH   64U
#define FT_SMARTIO_I2S_SAMPLE_WIDTH     16U

typedef struct
{
    bool initialized;
    bool streaming;
    uint32_t sample_rate;
    uint32_t frames_sent;
    uint32_t words_sent;
    uint32_t underruns;
    uint32_t dropped;
    uint32_t fifo_timeouts;
    int last_error;
} ft_smartio_i2s_status_t;

/*
 * Configure the SPI serializer, the Smart I/O timing fabric and the MCLK
 * generator. Returns RT_EOK when the controller is ready for playback.
 */
int ft_smartio_i2s_init(uint32_t sample_rate);

/*
 * Move a running controller to a different frame rate. The SPI bit clock and
 * the MCLK generator follow the new rate, the status counters are kept.
 */
int ft_smartio_i2s_reconfigure(uint32_t sample_rate);

/* Start / stop the serializer so a stream can be opened and closed. */
int ft_smartio_i2s_enable(void);
int ft_smartio_i2s_disable(void);

/*
 * Write interleaved stereo samples. The buffer holds signed 16-bit
 * left/right pairs in host order; the controller converts them into the
 * 32-bit I2S channel layout the serializer expects.
 */
int ft_smartio_i2s_write(const int16_t *samples, size_t sample_count);

int ft_smartio_i2s_get_status(ft_smartio_i2s_status_t *status);

#ifdef __cplusplus
}
#endif

#endif /* FEATHERTALK_SMARTIO_I2S_H */
