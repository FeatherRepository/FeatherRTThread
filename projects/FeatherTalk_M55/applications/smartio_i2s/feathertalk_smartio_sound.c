#include <rtthread.h>
#include <rtdevice.h>
#include <drivers/audio.h>
#include <stdbool.h>
#include <string.h>

#include "feathertalk_smartio_i2s.h"

rt_err_t ft_smartio_sound_register(void);

#define FT_SMARTIO_SOUND_DEVICE_NAME  "sound2"
#define FT_SMARTIO_SOUND_DEFAULT_VOL  70U
/* One I2S frame is two 16-bit samples. */
#define FT_SMARTIO_SOUND_FRAME_SAMPLES 2U

typedef struct
{
    struct rt_device parent;
    struct rt_audio_configure config;
    rt_uint8_t volume;
    rt_bool_t opened;
    rt_bool_t configured;
    /* Rate the controller was actually programmed with. It can differ from
     * config.samplerate when the format was changed while the device was
     * closed. */
    rt_uint32_t hw_rate;
    rt_bool_t have_previous;
    rt_int32_t previous_left;
    rt_int32_t previous_right;
    rt_uint32_t phase;
    /* Resampler phase is expressed in output-sample-rate units so the exact
     * 16/24/48/96 kHz ratios never accumulate a rounding error. */
    rt_uint32_t phase_step;
    rt_uint32_t output_rate;
    rt_int16_t buffer[256];
    rt_size_t buffer_count;
} ft_smartio_sound_device_t;

static ft_smartio_sound_device_t s_sound;

static bool ft_smartio_format_supported(uint32_t rate, uint8_t bits,
                                        uint8_t channels)
{
    if (rate != 16000U && rate != 24000U &&
        rate != 48000U && rate != 96000U)
        return false;
    if (bits != 16U && bits != 24U) return false;
    return channels == 1U || channels == 2U;
}

static rt_int32_t ft_smartio_read_sample(const rt_uint8_t *sample,
                                         uint8_t bits)
{
    if (bits == 16U)
    {
        rt_int16_t value = (rt_int16_t)((rt_uint16_t)sample[0] |
                                        ((rt_uint16_t)sample[1] << 8U));
        return (rt_int32_t)value << 8U;
    }
    {
        rt_int32_t value = (rt_int32_t)sample[0] |
                           ((rt_int32_t)sample[1] << 8U) |
                           ((rt_int32_t)sample[2] << 16U);
        if ((value & 0x00800000L) != 0) value |= ~0x00FFFFFFL;
        return value;
    }
}

static rt_int32_t ft_smartio_scale(rt_int32_t sample)
{
    if (s_sound.volume == 100U) return sample;
    return (rt_int32_t)(((rt_int64_t)sample * s_sound.volume) / 100);
}

static int ft_smartio_flush(void)
{
    int result;

    if (s_sound.buffer_count == 0U) return RT_EOK;
    result = ft_smartio_i2s_write(s_sound.buffer, s_sound.buffer_count);
    if (result == RT_EOK) s_sound.buffer_count = 0U;
    return result;
}

static int ft_smartio_emit(rt_int32_t left, rt_int32_t right)
{
    left = ft_smartio_scale(left);
    right = ft_smartio_scale(right);

    s_sound.buffer[s_sound.buffer_count++] = (rt_int16_t)(left >> 8U);
    s_sound.buffer[s_sound.buffer_count++] = (rt_int16_t)(right >> 8U);
    if (s_sound.buffer_count >= (sizeof(s_sound.buffer) /
                                 sizeof(s_sound.buffer[0])))
        return ft_smartio_flush();
    return RT_EOK;
}

static rt_err_t ft_smartio_init(struct rt_device *device)
{
    RT_UNUSED(device);
    s_sound.config.samplerate = 48000U;
    s_sound.config.channels = 2U;
    s_sound.config.samplebits = 16U;
    s_sound.volume = FT_SMARTIO_SOUND_DEFAULT_VOL;
    s_sound.opened = false;
    s_sound.configured = false;
    s_sound.phase = 0U;
    s_sound.buffer_count = 0U;
    return RT_EOK;
}

static rt_err_t ft_smartio_open(struct rt_device *device, rt_uint16_t oflag)
{
    RT_UNUSED(device);
    if ((oflag & RT_DEVICE_OFLAG_WRONLY) == 0U) return -RT_EIO;
    /*
     * The controller has to be programmed with the rate the stream runs at.
     * The format can be changed while the device is closed - the USB worker
     * closes and reopens the device to apply a new format - so the rate the
     * controller was programmed with has to be checked here as well.
     */
    if (!s_sound.configured || s_sound.hw_rate != s_sound.config.samplerate)
    {
        rt_err_t result = ft_smartio_i2s_init(s_sound.config.samplerate);
        if (result != RT_EOK) return result;
        s_sound.configured = true;
        s_sound.hw_rate = s_sound.config.samplerate;
    }
    (void)ft_smartio_i2s_enable();
    s_sound.opened = true;
    s_sound.have_previous = false;
    s_sound.phase = 0U;
    s_sound.buffer_count = 0U;
    return RT_EOK;
}

static rt_err_t ft_smartio_close(struct rt_device *device)
{
    RT_UNUSED(device);
    (void)ft_smartio_flush();
    (void)ft_smartio_i2s_disable();
    s_sound.opened = false;
    return RT_EOK;
}

static rt_ssize_t ft_smartio_read(struct rt_device *device, rt_off_t pos,
                                  void *buffer, rt_size_t size)
{
    RT_UNUSED(device);
    RT_UNUSED(pos);
    RT_UNUSED(buffer);
    RT_UNUSED(size);
    return 0;
}

static rt_ssize_t ft_smartio_write(struct rt_device *device, rt_off_t pos,
                                   const void *buffer, rt_size_t size)
{
    const rt_uint8_t *pcm = (const rt_uint8_t *)buffer;
    rt_size_t sample_bytes = s_sound.config.samplebits / 8U;
    rt_size_t frame_bytes = sample_bytes * s_sound.config.channels;
    rt_size_t frames;
    rt_size_t index;
    rt_err_t result = RT_EOK;

    RT_UNUSED(device);
    RT_UNUSED(pos);
    if (!s_sound.opened || pcm == RT_NULL || size == 0U ||
        frame_bytes == 0U || (size % frame_bytes) != 0U)
        return -RT_EINVAL;

    frames = size / frame_bytes;
    s_sound.phase_step = s_sound.config.samplerate;

    for (index = 0U; index < frames; index++)
    {
        rt_int32_t left = ft_smartio_read_sample(pcm,
                                     (rt_uint8_t)s_sound.config.samplebits);
        rt_int32_t right = s_sound.config.channels == 2U ?
            ft_smartio_read_sample(pcm + sample_bytes,
                                   (rt_uint8_t)s_sound.config.samplebits) : left;
        pcm += frame_bytes;

        if (!s_sound.have_previous)
        {
            s_sound.previous_left = left;
            s_sound.previous_right = right;
            s_sound.have_previous = true;
            s_sound.phase = 0U;
            continue;
        }
        while (s_sound.phase < s_sound.output_rate)
        {
            rt_int32_t out_left = s_sound.previous_left + (rt_int32_t)(
                ((rt_int64_t)(left - s_sound.previous_left) * s_sound.phase) /
                s_sound.output_rate);
            rt_int32_t out_right = s_sound.previous_right + (rt_int32_t)(
                ((rt_int64_t)(right - s_sound.previous_right) * s_sound.phase) /
                s_sound.output_rate);
            result = ft_smartio_emit(out_left, out_right);
            if (result != RT_EOK) break;
            s_sound.phase += s_sound.phase_step;
        }
        if (result != RT_EOK) break;
        s_sound.phase -= s_sound.output_rate;
        s_sound.previous_left = left;
        s_sound.previous_right = right;
    }

    if (result == RT_EOK) result = ft_smartio_flush();
    return result == RT_EOK ? (rt_ssize_t)size : (rt_ssize_t)result;
}

static rt_err_t ft_smartio_control(struct rt_device *device, int cmd,
                                   void *args)
{
    struct rt_audio_caps *caps = (struct rt_audio_caps *)args;

    RT_UNUSED(device);
    if (caps == RT_NULL) return -RT_EINVAL;
    if (cmd == AUDIO_CTL_GETCAPS)
    {
        if (caps->main_type == AUDIO_TYPE_OUTPUT &&
            caps->sub_type == AUDIO_DSP_PARAM)
        {
            caps->udata.config = s_sound.config;
            return RT_EOK;
        }
        if (caps->main_type == AUDIO_TYPE_MIXER &&
            caps->sub_type == AUDIO_MIXER_VOLUME)
        {
            caps->udata.value = s_sound.volume;
            return RT_EOK;
        }
        if (caps->main_type == AUDIO_TYPE_MIXER &&
            caps->sub_type == AUDIO_MIXER_QUERY)
        {
            caps->udata.mask = AUDIO_MIXER_VOLUME;
            return RT_EOK;
        }
        return -RT_EINVAL;
    }
    if (cmd == AUDIO_CTL_CONFIGURE)
    {
        if (caps->main_type == AUDIO_TYPE_MIXER &&
            caps->sub_type == AUDIO_MIXER_VOLUME)
        {
            rt_uint8_t volume = (rt_uint8_t)caps->udata.value;
            if (volume > 100U) volume = 100U;
            s_sound.volume = volume;
            return RT_EOK;
        }
        if (caps->main_type == AUDIO_TYPE_OUTPUT &&
            caps->sub_type == AUDIO_DSP_PARAM)
        {
            struct rt_audio_configure candidate = caps->udata.config;
            if (!ft_smartio_format_supported(candidate.samplerate,
                    (rt_uint8_t)candidate.samplebits,
                    (rt_uint8_t)candidate.channels))
                return -RT_EINVAL;
            if (s_sound.opened)
            {
                /*
                 * The rate changed while the device was open. That happens
                 * when the USB host negotiates a new rate after the stream
                 * has already started. The controller has to follow, otherwise
                 * the serializer keeps running at the old rate and the
                 * transmit FIFO overflows.
                 */
                rt_err_t result = ft_smartio_i2s_reconfigure(candidate.samplerate);
                if (result != RT_EOK) return result;
                s_sound.hw_rate = candidate.samplerate;
            }
            s_sound.config = candidate;
            s_sound.output_rate = candidate.samplerate;
            s_sound.have_previous = false;
            s_sound.phase = 0U;
            s_sound.buffer_count = 0U;
            return RT_EOK;
        }
    }
    return -RT_EINVAL;
}

#ifdef RT_USING_DEVICE_OPS
static const struct rt_device_ops ft_smartio_ops =
{
    ft_smartio_init,
    ft_smartio_open,
    ft_smartio_close,
    ft_smartio_read,
    ft_smartio_write,
    ft_smartio_control
};
#endif

rt_err_t ft_smartio_sound_register(void)
{
    rt_err_t result;

    memset(&s_sound, 0, sizeof(s_sound));
    s_sound.output_rate = 48000U;
    s_sound.have_previous = false;
#ifdef RT_USING_DEVICE_OPS
    s_sound.parent.ops = &ft_smartio_ops;
#else
    s_sound.parent.init = ft_smartio_init;
    s_sound.parent.open = ft_smartio_open;
    s_sound.parent.close = ft_smartio_close;
    s_sound.parent.read = ft_smartio_read;
    s_sound.parent.write = ft_smartio_write;
    s_sound.parent.control = ft_smartio_control;
#endif
    s_sound.parent.user_data = &s_sound;
    result = rt_device_register(&s_sound.parent, FT_SMARTIO_SOUND_DEVICE_NAME,
                                RT_DEVICE_FLAG_WRONLY);
    if (result != RT_EOK) return result;
    result = rt_device_init(&s_sound.parent);
    if (result == RT_EOK)
        rt_kprintf("smartio-i2s: sound2 registered (SPI+Smart I/O I2S)\n");
    return result;
}

static int ft_smartio_sound_init(void)
{
    return (int)ft_smartio_sound_register();
}
INIT_APP_EXPORT(ft_smartio_sound_init);
