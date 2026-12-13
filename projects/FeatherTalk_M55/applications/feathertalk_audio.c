#include <rtthread.h>
#include <rtdevice.h>
#include <stdlib.h>
#include <string.h>

#include "feathertalk_audio.h"
#ifdef FEATHERTALK_USING_FPGA_AUDIO_BRIDGE
#include "fpga_audio_bridge/feathertalk_fpga_audio_bridge.h"
#endif
#ifdef FEATHERTALK_USING_SMARTIO_I2S
#include "smartio_i2s/feathertalk_smartio_sound.h"
#include "smartio_i2s/feathertalk_smartio_i2s.h"
#endif

#ifdef RT_USING_AUDIO
#include <drivers/audio.h>

#define FT_AUDIO_ONBOARD_DEVICE "sound0"
#define FT_AUDIO_FPGA_DEVICE    "sound1"
#define FT_AUDIO_SMARTIO_DEVICE "sound2"
#define FT_AUDIO_INPUT_DEVICE   "mic0"
#define FT_AUDIO_INPUT_GAIN_MAX 75U

/* These are driver capabilities, not UI choices.  Keeping the table beside
 * sound0's adapter gives every consumer (local settings, UAC and MSH) the
 * same source of truth when the codec/TDM implementation changes. */
static const uint32_t s_output_sample_rates[] = {16000U, 24000U, 48000U, 96000U};
static const uint8_t s_output_sample_bits[] = {16U, 24U};
static const uint8_t s_output_channels[] = {1U, 2U};
static volatile ft_audio_output_owner_t s_output_owner =
    FT_AUDIO_OUTPUT_OWNER_NONE;
#ifdef FEATHERTALK_USING_SMARTIO_I2S
/* The external I2S codec on sound2 is the default output for UAC playback. */
static ft_audio_output_device_t s_output_device = FT_AUDIO_OUTPUT_SMARTIO_I2S;
#else
static ft_audio_output_device_t s_output_device = FT_AUDIO_OUTPUT_ONBOARD;
#endif
static uint8_t s_output_volume = 70U;
/*
 * The stream format that was last requested. A device keeps its own format,
 * so the format has to be handed over when the output device changes,
 * otherwise a freshly selected device would start with its own default rate
 * while the source keeps streaming at the negotiated rate.
 */
static uint32_t s_cur_format_rate = 16000U;
static uint8_t s_cur_format_bits = 16U;
static uint8_t s_cur_format_channels = 2U;

static int audio_set_level(const char *device_name, uint8_t value);

static const char *audio_output_device_name(ft_audio_output_device_t device)
{
    switch (device)
    {
#ifdef FEATHERTALK_USING_SMARTIO_I2S
    case FT_AUDIO_OUTPUT_SMARTIO_I2S:
        return FT_AUDIO_SMARTIO_DEVICE;
#endif
    case FT_AUDIO_OUTPUT_FPGA_I2S:
        return FT_AUDIO_FPGA_DEVICE;
    default:
        return FT_AUDIO_ONBOARD_DEVICE;
    }
}

const char *ft_audio_get_output_device_name(void)
{
    return audio_output_device_name(s_output_device);
}

ft_audio_output_device_t ft_audio_get_output_device(void)
{
    return s_output_device;
}

int ft_audio_get_output_device_info(ft_audio_output_device_t device,
                                    ft_audio_output_device_info_t *info)
{
    rt_device_t rt_device;

    if (info == RT_NULL ||
        (device != FT_AUDIO_OUTPUT_ONBOARD &&
         device != FT_AUDIO_OUTPUT_FPGA_I2S &&
         device != FT_AUDIO_OUTPUT_SMARTIO_I2S))
        return -RT_EINVAL;
    memset(info, 0, sizeof(*info));
    info->selected = device == s_output_device;
    if (device == FT_AUDIO_OUTPUT_FPGA_I2S)
    {
#ifdef FEATHERTALK_USING_FPGA_AUDIO_BRIDGE
        ft_fpga_audio_bridge_status_t bridge;
        info->supported = true;
        rt_device = rt_device_find(FT_AUDIO_FPGA_DEVICE);
        info->registered = rt_device != RT_NULL;
        info->ready = info->registered &&
            (rt_device->flag & RT_DEVICE_FLAG_ACTIVATED) != 0U;
        if (ft_fpga_audio_bridge_get_status(&bridge) == RT_EOK)
        {
            info->transport_ready = bridge.ready;
            info->transport_frames = bridge.frames_sent;
            info->last_error = bridge.last_error;
            info->ready = info->ready && bridge.initialized;
        }
#else
        rt_device = RT_NULL;
        info->last_error = -RT_ENOSYS;
#endif
    }
    else if (device == FT_AUDIO_OUTPUT_SMARTIO_I2S)
    {
#ifdef FEATHERTALK_USING_SMARTIO_I2S
        ft_smartio_i2s_status_t status;
        info->supported = true;
        rt_device = rt_device_find(FT_AUDIO_SMARTIO_DEVICE);
        info->registered = rt_device != RT_NULL;
        /* The controller is configured on first open, so the device itself
         * being registered is what makes it selectable. The transport state
         * is reported separately. */
        info->ready = info->registered;
        if (ft_smartio_i2s_get_status(&status) == RT_EOK)
        {
            info->transport_ready = status.initialized;
            info->transport_frames = status.frames_sent;
            info->last_error = status.last_error;
        }
#else
        rt_device = RT_NULL;
        info->last_error = -RT_ENOSYS;
#endif
    }
    else
    {
        info->supported = true;
        rt_device = rt_device_find(FT_AUDIO_ONBOARD_DEVICE);
        info->registered = rt_device != RT_NULL;
        info->ready = info->registered &&
            (rt_device->flag & RT_DEVICE_FLAG_ACTIVATED) != 0U;
        info->transport_ready = info->ready;
    }
    return RT_EOK;
}

int ft_audio_select_output(ft_audio_output_device_t device)
{
    ft_audio_output_device_info_t info;
    rt_base_t level;
    int result;

    result = ft_audio_get_output_device_info(device, &info);
    if (result != RT_EOK) return result;
    if (!info.supported || !info.ready) return -RT_ENOSYS;
    if (device == s_output_device) return RT_EOK;
    level = rt_hw_interrupt_disable();
    if (s_output_owner != FT_AUDIO_OUTPUT_OWNER_NONE)
        result = -RT_EBUSY;
    else
    {
        s_output_device = device;
        result = RT_EOK;
    }
    rt_hw_interrupt_enable(level);
    if (result == RT_EOK)
    {
        /*
         * The newly selected device keeps its own format, so it has to be
         * handed the format the source is currently streaming at. Without it a
         * device that starts at its own default rate would overflow its
         * transmit path as soon as the host negotiates a different rate.
         */
        (void)ft_audio_set_output_format(s_cur_format_rate,
                                         s_cur_format_bits,
                                         s_cur_format_channels);
        (void)audio_set_level(ft_audio_get_output_device_name(), s_output_volume);
    }
    return result;
}

int ft_audio_claim_output(ft_audio_output_owner_t owner)
{
    rt_base_t level;
    int result = RT_EOK;
    if (owner == FT_AUDIO_OUTPUT_OWNER_NONE) return -RT_EINVAL;
    level = rt_hw_interrupt_disable();
    if (s_output_owner != FT_AUDIO_OUTPUT_OWNER_NONE &&
        s_output_owner != owner)
        result = -RT_EBUSY;
    else
        s_output_owner = owner;
    rt_hw_interrupt_enable(level);
    return result;
}

void ft_audio_release_output(ft_audio_output_owner_t owner)
{
    rt_base_t level;
    level = rt_hw_interrupt_disable();
    if (s_output_owner == owner) s_output_owner = FT_AUDIO_OUTPUT_OWNER_NONE;
    rt_hw_interrupt_enable(level);
}

ft_audio_output_owner_t ft_audio_get_output_owner(void)
{
    return s_output_owner;
}

static void audio_fill_output_capabilities(ft_audio_status_t *status)
{
    status->output_volume_max = AUDIO_VOLUME_MAX;
    status->input_gain_max = FT_AUDIO_INPUT_GAIN_MAX;
    status->output_sample_rate_count =
        (uint8_t)(sizeof(s_output_sample_rates) / sizeof(s_output_sample_rates[0]));
    status->output_sample_bits_count =
        (uint8_t)(sizeof(s_output_sample_bits) / sizeof(s_output_sample_bits[0]));
    status->output_channel_count =
        (uint8_t)(sizeof(s_output_channels) / sizeof(s_output_channels[0]));
    memcpy(status->output_sample_rates, s_output_sample_rates,
           sizeof(s_output_sample_rates));
    memcpy(status->output_sample_bits_supported, s_output_sample_bits,
           sizeof(s_output_sample_bits));
    memcpy(status->output_channels_supported, s_output_channels,
           sizeof(s_output_channels));
}

static int audio_get_caps(rt_device_t device, int main_type,
                          struct rt_audio_caps *caps)
{
    memset(caps, 0, sizeof(*caps));
    caps->main_type = main_type;
    caps->sub_type = AUDIO_DSP_PARAM;
    return rt_device_control(device, AUDIO_CTL_GETCAPS, caps);
}

static int audio_get_level(rt_device_t device, uint8_t *value)
{
    struct rt_audio_caps caps;
    int result;

    memset(&caps, 0, sizeof(caps));
    caps.main_type = AUDIO_TYPE_MIXER;
    caps.sub_type = AUDIO_MIXER_VOLUME;
    result = rt_device_control(device, AUDIO_CTL_GETCAPS, &caps);
    if (result == RT_EOK)
        *value = (uint8_t)caps.udata.value;
    return result;
}

static int audio_set_level(const char *device_name, uint8_t value)
{
    struct rt_audio_caps caps;
    rt_device_t device = rt_device_find(device_name);
    int result;

    if (device == RT_NULL) return -RT_ENOSYS;
    result = rt_device_init(device);
    if (result != RT_EOK) return result;
    memset(&caps, 0, sizeof(caps));
    caps.main_type = AUDIO_TYPE_MIXER;
    caps.sub_type = AUDIO_MIXER_VOLUME;
    caps.udata.value = value;
    return rt_device_control(device, AUDIO_CTL_CONFIGURE, &caps);
}

int ft_audio_get_status(ft_audio_status_t *status)
{
    struct rt_audio_caps caps;
    rt_device_t output;
    rt_device_t input;
    int result = RT_EOK;
    int current;

    if (status == RT_NULL) return -RT_EINVAL;
    memset(status, 0, sizeof(*status));
    audio_fill_output_capabilities(status);
    status->output_device = s_output_device;
    status->analog_input_supported = false;

    output = rt_device_find(ft_audio_get_output_device_name());
    input = rt_device_find(FT_AUDIO_INPUT_DEVICE);
    status->output_registered = output != RT_NULL;
    status->input_registered = input != RT_NULL;
    status->output_ready = output != RT_NULL &&
        (output->flag & RT_DEVICE_FLAG_ACTIVATED) != 0U;
    status->input_ready = input != RT_NULL &&
        (input->flag & RT_DEVICE_FLAG_ACTIVATED) != 0U;

    if (status->output_ready)
    {
        current = audio_get_caps(output, AUDIO_TYPE_OUTPUT, &caps);
        if (current == RT_EOK)
        {
            status->output_sample_rate = caps.udata.config.samplerate;
            status->output_channels = (uint8_t)caps.udata.config.channels;
            status->output_sample_bits = (uint8_t)caps.udata.config.samplebits;
        }
        else
        {
            result = current;
        }
        current = audio_get_level(output, &status->output_volume);
        if (current != RT_EOK) result = current;
    }
    else
    {
        result = -RT_ENOSYS;
    }

    if (status->input_ready)
    {
        current = audio_get_caps(input, AUDIO_TYPE_INPUT, &caps);
        if (current == RT_EOK)
        {
            status->input_sample_rate = caps.udata.config.samplerate;
            status->input_channels = (uint8_t)caps.udata.config.channels;
            status->input_sample_bits = (uint8_t)caps.udata.config.samplebits;
        }
        else
        {
            result = current;
        }
        current = audio_get_level(input, &status->input_gain);
        if (current != RT_EOK) result = current;
    }
    else
    {
        result = -RT_ENOSYS;
    }

    status->last_error = result;
    return (status->output_ready || status->input_ready) ? RT_EOK : result;
}

int ft_audio_set_output_volume(uint8_t volume)
{
    int result;
    if (volume > AUDIO_VOLUME_MAX) volume = AUDIO_VOLUME_MAX;
    result = audio_set_level(ft_audio_get_output_device_name(), volume);
    if (result == RT_EOK) s_output_volume = volume;
    return result;
}

int ft_audio_set_input_gain(uint8_t gain)
{
    if (gain > FT_AUDIO_INPUT_GAIN_MAX) gain = FT_AUDIO_INPUT_GAIN_MAX;
    return audio_set_level(FT_AUDIO_INPUT_DEVICE, gain);
}

bool ft_audio_output_format_supported(uint32_t sample_rate,
                                      uint8_t sample_bits,
                                      uint8_t channels)
{
    size_t i;
    bool rate_supported = false;
    bool bits_supported = false;
    bool channels_supported = false;
    for (i = 0U; i < sizeof(s_output_sample_rates) / sizeof(s_output_sample_rates[0]); i++)
        if (s_output_sample_rates[i] == sample_rate) rate_supported = true;
    for (i = 0U; i < sizeof(s_output_sample_bits) / sizeof(s_output_sample_bits[0]); i++)
        if (s_output_sample_bits[i] == sample_bits) bits_supported = true;
    for (i = 0U; i < sizeof(s_output_channels) / sizeof(s_output_channels[0]); i++)
        if (s_output_channels[i] == channels) channels_supported = true;
    return rate_supported && bits_supported && channels_supported;
}

int ft_audio_set_output_format(uint32_t sample_rate, uint8_t sample_bits,
                               uint8_t channels)
{
    struct rt_audio_caps caps;
    rt_device_t device;
    int result;

    if (!ft_audio_output_format_supported(sample_rate, sample_bits, channels))
        return -RT_EINVAL;
    device = rt_device_find(ft_audio_get_output_device_name());
    if (device == RT_NULL) return -RT_ENOSYS;
    result = rt_device_init(device);
    if (result != RT_EOK) return result;
    memset(&caps, 0, sizeof(caps));
    caps.main_type = AUDIO_TYPE_OUTPUT;
    caps.sub_type = AUDIO_DSP_PARAM;
    caps.udata.config.samplerate = sample_rate;
    caps.udata.config.samplebits = sample_bits;
    caps.udata.config.channels = channels;
    result = rt_device_control(device, AUDIO_CTL_CONFIGURE, &caps);
    if (result == RT_EOK)
    {
        s_cur_format_rate = sample_rate;
        s_cur_format_bits = sample_bits;
        s_cur_format_channels = channels;
    }
    return result;
}

#ifdef RT_USING_MSH
static int feather_audio_status(int argc, char **argv)
{
    ft_audio_status_t status;
    int result;

    RT_UNUSED(argc);
    RT_UNUSED(argv);
    result = ft_audio_get_status(&status);
    rt_kprintf("output %s (selected): %s/%s, %lu Hz, %u ch, %u bit, volume %u\n",
               ft_audio_get_output_device_name(),
               status.output_registered ? "registered" : "missing",
               status.output_ready ? "ready" : "not-ready",
               (unsigned long)status.output_sample_rate,
               status.output_channels, status.output_sample_bits,
               status.output_volume);
#ifdef FEATHERTALK_USING_FPGA_AUDIO_BRIDGE
    {
        ft_audio_output_device_info_t info;
        if (ft_audio_get_output_device_info(FT_AUDIO_OUTPUT_FPGA_I2S,
                                            &info) == RT_EOK)
            rt_kprintf("output sound1 FPGA-I2S: %s/%s, READY=%s, frames=%lu, err=%d\n",
                       info.registered ? "registered" : "missing",
                       info.ready ? "ready" : "not-ready",
                       info.transport_ready ? "high" : "low",
                       (unsigned long)info.transport_frames, info.last_error);
    }
#endif
#ifdef FEATHERTALK_USING_SMARTIO_I2S
    {
        ft_audio_output_device_info_t info;
        if (ft_audio_get_output_device_info(FT_AUDIO_OUTPUT_SMARTIO_I2S,
                                            &info) == RT_EOK)
            rt_kprintf("output sound2 SmartIO-I2S: %s/%s, transport=%s, frames=%lu, err=%d\n",
                       info.registered ? "registered" : "missing",
                       info.ready ? "ready" : "not-ready",
                       info.transport_ready ? "high" : "low",
                       (unsigned long)info.transport_frames, info.last_error);
    }
#endif
    rt_kprintf("input mic0: %s/%s, %lu Hz, %u ch, %u bit, gain %u\n",
               status.input_registered ? "registered" : "missing",
               status.input_ready ? "ready" : "not-ready",
               (unsigned long)status.input_sample_rate,
               status.input_channels, status.input_sample_bits,
               status.input_gain);
    rt_kprintf("analog input: driver unavailable, result %d\n", result);
    return result;
}
MSH_CMD_EXPORT(feather_audio_status, Show FeatherTalk audio devices and levels.);

/* Provided by the UI shell when enabled; optional for headless builds. */
extern int ft_preferences_sync_audio_output_device(uint8_t device)
    __attribute__((weak));

static int feather_audio_output(int argc, char **argv)
{
    ft_audio_output_device_t device;
    int result;

    if (argc == 1)
    {
        rt_kprintf("local output: %s (onboard=sound0, fpga=sound1, smartio=sound2)\n",
                   ft_audio_get_output_device_name());
        return RT_EOK;
    }
    if (argc != 2) return -RT_EINVAL;
    if (rt_strcmp(argv[1], "onboard") == 0 ||
        rt_strcmp(argv[1], "sound0") == 0)
        device = FT_AUDIO_OUTPUT_ONBOARD;
    else if (rt_strcmp(argv[1], "fpga") == 0 ||
             rt_strcmp(argv[1], "sound1") == 0)
        device = FT_AUDIO_OUTPUT_FPGA_I2S;
#ifdef FEATHERTALK_USING_SMARTIO_I2S
    else if (rt_strcmp(argv[1], "smartio") == 0 ||
             rt_strcmp(argv[1], "sound2") == 0)
        device = FT_AUDIO_OUTPUT_SMARTIO_I2S;
#endif
    else
    {
        rt_kprintf("usage: feather_audio_output sound0|fpga|smartio\n");
        return -RT_EINVAL;
    }
    result = ft_audio_select_output(device);
    if (result == RT_EOK && ft_preferences_sync_audio_output_device != RT_NULL)
    {
        /* Keep the UI preference store in sync so the choice survives reboot. */
        (void)ft_preferences_sync_audio_output_device((uint8_t)device);
    }
    rt_kprintf("local output %s -> %d\n",
               ft_audio_get_output_device_name(), result);
    return result;
}
MSH_CMD_EXPORT(feather_audio_output, Select onboard / FPGA-I2S / SmartIO-I2S local output.);

static int feather_audio_format(int argc, char **argv)
{
    uint32_t sample_rate;
    uint8_t sample_bits;
    uint8_t channels;
    int result;

    if (argc != 4)
    {
        rt_kprintf("usage: feather_audio_format <16000|24000|48000|96000> <16|24> <1|2>\n");
        return -RT_EINVAL;
    }
    sample_rate = (uint32_t)strtoul(argv[1], RT_NULL, 10);
    sample_bits = (uint8_t)strtoul(argv[2], RT_NULL, 10);
    channels = (uint8_t)strtoul(argv[3], RT_NULL, 10);
    result = ft_audio_set_output_format(sample_rate, sample_bits, channels);
    rt_kprintf("%s format: %lu Hz, %u bit, %u ch -> %d\n",
               ft_audio_get_output_device_name(),
               (unsigned long)sample_rate, sample_bits, channels, result);
    return result;
}
MSH_CMD_EXPORT(feather_audio_format, Configure selected output rate depth and channels.);

static int feather_audio_volume(int argc, char **argv)
{
    ft_audio_status_t st;

    if (argc == 2)
    {
        int v = atoi(argv[1]);
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        ft_audio_set_output_volume((uint8_t)v);
    }
    ft_audio_get_status(&st);
    rt_kprintf("%s volume=%u\n", ft_audio_get_output_device_name(),
               st.output_volume);
    return 0;
}
MSH_CMD_EXPORT(feather_audio_volume, Set or show selected output volume 0-100.);
#endif

#else /* RT_USING_AUDIO */

int ft_audio_get_status(ft_audio_status_t *status)
{
    if (status == RT_NULL) return -RT_EINVAL;
    memset(status, 0, sizeof(*status));
    status->last_error = -RT_ENOSYS;
    return -RT_ENOSYS;
}

int ft_audio_select_output(ft_audio_output_device_t device)
{
    RT_UNUSED(device);
    return -RT_ENOSYS;
}

ft_audio_output_device_t ft_audio_get_output_device(void)
{
    return FT_AUDIO_OUTPUT_ONBOARD;
}

const char *ft_audio_get_output_device_name(void)
{
    return "sound0";
}

int ft_audio_get_output_device_info(ft_audio_output_device_t device,
                                    ft_audio_output_device_info_t *info)
{
    if (info == RT_NULL) return -RT_EINVAL;
    memset(info, 0, sizeof(*info));
    info->selected = device == FT_AUDIO_OUTPUT_ONBOARD;
    info->last_error = -RT_ENOSYS;
    return RT_EOK;
}

int ft_audio_set_output_volume(uint8_t volume)
{
    RT_UNUSED(volume);
    return -RT_ENOSYS;
}

int ft_audio_set_input_gain(uint8_t gain)
{
    RT_UNUSED(gain);
    return -RT_ENOSYS;
}

bool ft_audio_output_format_supported(uint32_t sample_rate,
                                      uint8_t sample_bits,
                                      uint8_t channels)
{
    RT_UNUSED(sample_rate);
    RT_UNUSED(sample_bits);
    RT_UNUSED(channels);
    return false;
}

int ft_audio_set_output_format(uint32_t sample_rate, uint8_t sample_bits,
                               uint8_t channels)
{
    RT_UNUSED(sample_rate);
    RT_UNUSED(sample_bits);
    RT_UNUSED(channels);
    return -RT_ENOSYS;
}

int ft_audio_claim_output(ft_audio_output_owner_t owner)
{
    RT_UNUSED(owner);
    return -RT_ENOSYS;
}

void ft_audio_release_output(ft_audio_output_owner_t owner)
{
    RT_UNUSED(owner);
}

ft_audio_output_owner_t ft_audio_get_output_owner(void)
{
    return FT_AUDIO_OUTPUT_OWNER_NONE;
}

#endif /* RT_USING_AUDIO */
