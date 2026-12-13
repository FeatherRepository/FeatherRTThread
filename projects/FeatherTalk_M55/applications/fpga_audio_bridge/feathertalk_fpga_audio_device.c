#include <rtthread.h>
#include <rtdevice.h>
#include <drivers/audio.h>
#include <string.h>

#include "feathertalk_fpga_audio_bridge.h"

#define FT_FPGA_SOUND_DEVICE_NAME       "sound1"
#define FT_FPGA_SOUND_DEFAULT_VOLUME    70U
/* Resampler phase is expressed in output-sample-rate units, not rounded Q16.
 * Exact 16/24/48/96 kHz ratios therefore never overrun or underflow phase. */
#define FT_FPGA_SOUND_PHASE_ONE         FT_FPGA_AUDIO_SAMPLE_RATE

typedef struct
{
    struct rt_device parent;
    struct rt_audio_configure config;
    rt_uint8_t volume;
    rt_bool_t opened;
    rt_bool_t writing;
    rt_bool_t have_previous;
    rt_int32_t previous_left;
    rt_int32_t previous_right;
    rt_uint32_t phase;
    rt_uint8_t wire[FT_FPGA_AUDIO_BURST_FRAMES * FT_FPGA_AUDIO_FRAME_BYTES];
    rt_size_t wire_frames;
} ft_fpga_sound_device_t;

static ft_fpga_sound_device_t s_sound;

static rt_bool_t fpga_sound_format_supported(uint32_t rate, uint8_t bits,
                                             uint8_t channels)
{
    if (rate != 16000U && rate != 24000U &&
        rate != 48000U && rate != 96000U)
        return RT_FALSE;
    if (bits != 16U && bits != 24U) return RT_FALSE;
    return channels == 1U || channels == 2U;
}

static rt_int32_t fpga_sound_read_sample(const rt_uint8_t *sample,
                                         uint8_t bits)
{
    if (bits == 16U)
    {
        rt_int16_t value = (rt_int16_t)((rt_uint16_t)sample[0] |
                                       ((rt_uint16_t)sample[1] << 8U));
        return (rt_int32_t)value << 8U;
    }
    else
    {
        rt_int32_t value = (rt_int32_t)sample[0] |
                           ((rt_int32_t)sample[1] << 8U) |
                           ((rt_int32_t)sample[2] << 16U);
        if ((value & 0x00800000L) != 0) value |= ~0x00FFFFFFL;
        return value;
    }
}

static rt_err_t fpga_sound_flush(void)
{
    rt_err_t result = RT_EOK;

    if (s_sound.wire_frames != 0U)
    {
        result = ft_fpga_audio_bridge_write_s24le(s_sound.wire,
                                                  s_sound.wire_frames);
        if (result == RT_EOK) s_sound.wire_frames = 0U;
    }
    return result;
}

static rt_err_t fpga_sound_emit(rt_int32_t left, rt_int32_t right)
{
    rt_uint8_t *out;
    rt_uint32_t sample;

    if (s_sound.volume != AUDIO_VOLUME_MAX)
    {
        left = (rt_int32_t)(((rt_int64_t)left * s_sound.volume) /
                            AUDIO_VOLUME_MAX);
        right = (rt_int32_t)(((rt_int64_t)right * s_sound.volume) /
                             AUDIO_VOLUME_MAX);
    }
    out = s_sound.wire + s_sound.wire_frames * FT_FPGA_AUDIO_FRAME_BYTES;
    sample = (rt_uint32_t)left & 0x00FFFFFFUL;
    out[0] = (rt_uint8_t)sample;
    out[1] = (rt_uint8_t)(sample >> 8U);
    out[2] = (rt_uint8_t)(sample >> 16U);
    sample = (rt_uint32_t)right & 0x00FFFFFFUL;
    out[3] = (rt_uint8_t)sample;
    out[4] = (rt_uint8_t)(sample >> 8U);
    out[5] = (rt_uint8_t)(sample >> 16U);
    s_sound.wire_frames++;
    if (s_sound.wire_frames == FT_FPGA_AUDIO_BURST_FRAMES)
        return fpga_sound_flush();
    return RT_EOK;
}

static rt_err_t fpga_sound_init(struct rt_device *device)
{
    RT_UNUSED(device);
    s_sound.config.samplerate = 16000U;
    s_sound.config.channels = 2U;
    s_sound.config.samplebits = 16U;
    s_sound.volume = FT_FPGA_SOUND_DEFAULT_VOLUME;
    s_sound.opened = RT_FALSE;
    s_sound.writing = RT_FALSE;
    s_sound.have_previous = RT_FALSE;
    s_sound.phase = 0U;
    s_sound.wire_frames = 0U;
    return RT_EOK;
}

static rt_err_t fpga_sound_open(struct rt_device *device, rt_uint16_t oflag)
{
    ft_fpga_audio_bridge_status_t status;

    RT_UNUSED(device);
    if ((oflag & RT_DEVICE_OFLAG_WRONLY) == 0U) return -RT_EIO;
    if (ft_fpga_audio_bridge_get_status(&status) != RT_EOK ||
        !status.initialized)
        return -RT_ENOSYS;
    s_sound.opened = RT_TRUE;
    s_sound.have_previous = RT_FALSE;
    s_sound.phase = 0U;
    s_sound.wire_frames = 0U;
    return RT_EOK;
}

static rt_err_t fpga_sound_close(struct rt_device *device)
{
    RT_UNUSED(device);
    s_sound.opened = RT_FALSE;
    s_sound.have_previous = RT_FALSE;
    s_sound.phase = 0U;
    s_sound.wire_frames = 0U;
    return RT_EOK;
}

static rt_ssize_t fpga_sound_read(struct rt_device *device, rt_off_t pos,
                                  void *buffer, rt_size_t size)
{
    RT_UNUSED(device);
    RT_UNUSED(pos);
    RT_UNUSED(buffer);
    RT_UNUSED(size);
    return 0;
}

static rt_ssize_t fpga_sound_write(struct rt_device *device, rt_off_t pos,
                                   const void *buffer, rt_size_t size)
{
    const rt_uint8_t *pcm = (const rt_uint8_t *)buffer;
    rt_size_t sample_bytes = s_sound.config.samplebits / 8U;
    rt_size_t frame_bytes = sample_bytes * s_sound.config.channels;
    rt_size_t frames;
    rt_size_t index;
    rt_uint32_t phase_step;
    rt_err_t result = RT_EOK;

    RT_UNUSED(device);
    RT_UNUSED(pos);
    if (!s_sound.opened || pcm == RT_NULL || size == 0U ||
        frame_bytes == 0U || (size % frame_bytes) != 0U)
        return -RT_EINVAL;

    frames = size / frame_bytes;
    phase_step = s_sound.config.samplerate;
    s_sound.writing = RT_TRUE;
    for (index = 0U; index < frames; index++)
    {
        rt_int32_t left = fpga_sound_read_sample(
            pcm, (rt_uint8_t)s_sound.config.samplebits);
        rt_int32_t right = s_sound.config.channels == 2U ?
            fpga_sound_read_sample(pcm + sample_bytes,
                                   (rt_uint8_t)s_sound.config.samplebits) : left;
        pcm += frame_bytes;

        if (!s_sound.have_previous)
        {
            s_sound.previous_left = left;
            s_sound.previous_right = right;
            s_sound.have_previous = RT_TRUE;
            s_sound.phase = 0U;
            continue;
        }
        while (s_sound.phase < FT_FPGA_SOUND_PHASE_ONE)
        {
            rt_int32_t out_left = s_sound.previous_left + (rt_int32_t)(
                ((rt_int64_t)(left - s_sound.previous_left) * s_sound.phase) /
                FT_FPGA_SOUND_PHASE_ONE);
            rt_int32_t out_right = s_sound.previous_right + (rt_int32_t)(
                ((rt_int64_t)(right - s_sound.previous_right) * s_sound.phase) /
                FT_FPGA_SOUND_PHASE_ONE);
            result = fpga_sound_emit(out_left, out_right);
            if (result != RT_EOK) break;
            s_sound.phase += phase_step;
        }
        if (result != RT_EOK) break;
        s_sound.phase -= FT_FPGA_SOUND_PHASE_ONE;
        s_sound.previous_left = left;
        s_sound.previous_right = right;
    }
    if (result == RT_EOK) result = fpga_sound_flush();
    s_sound.writing = RT_FALSE;
    return result == RT_EOK ? (rt_ssize_t)size : (rt_ssize_t)result;
}

static rt_err_t fpga_sound_control(struct rt_device *device, int cmd,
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
            if (volume > AUDIO_VOLUME_MAX) volume = AUDIO_VOLUME_MAX;
            s_sound.volume = volume;
            return RT_EOK;
        }
        if (caps->main_type == AUDIO_TYPE_OUTPUT &&
            caps->sub_type == AUDIO_DSP_PARAM)
        {
            struct rt_audio_configure candidate = caps->udata.config;
            if (!fpga_sound_format_supported(candidate.samplerate,
                    (rt_uint8_t)candidate.samplebits,
                    (rt_uint8_t)candidate.channels))
                return -RT_EINVAL;
            if (s_sound.writing) return -RT_EBUSY;
            s_sound.config = candidate;
            s_sound.have_previous = RT_FALSE;
            s_sound.phase = 0U;
            s_sound.wire_frames = 0U;
            return RT_EOK;
        }
    }
    return -RT_EINVAL;
}

#ifdef RT_USING_DEVICE_OPS
static const struct rt_device_ops fpga_sound_ops =
{
    fpga_sound_init,
    fpga_sound_open,
    fpga_sound_close,
    fpga_sound_read,
    fpga_sound_write,
    fpga_sound_control
};
#endif

rt_err_t ft_fpga_audio_device_register(void)
{
    rt_err_t result;

    rt_memset(&s_sound, 0, sizeof(s_sound));
    s_sound.parent.type = RT_Device_Class_Sound;
#ifdef RT_USING_DEVICE_OPS
    s_sound.parent.ops = &fpga_sound_ops;
#else
    s_sound.parent.init = fpga_sound_init;
    s_sound.parent.open = fpga_sound_open;
    s_sound.parent.close = fpga_sound_close;
    s_sound.parent.read = fpga_sound_read;
    s_sound.parent.write = fpga_sound_write;
    s_sound.parent.control = fpga_sound_control;
#endif
    s_sound.parent.user_data = &s_sound;
    result = rt_device_register(&s_sound.parent, FT_FPGA_SOUND_DEVICE_NAME,
                                RT_DEVICE_FLAG_WRONLY);
    if (result != RT_EOK) return result;
    result = rt_device_init(&s_sound.parent);
    if (result == RT_EOK)
        rt_kprintf("fpga-audio: sound1 registered (96 kHz/24-bit/stereo DAC)\n");
    return result;
}
