#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "rtdevice.h"
#include "drivers/audio.h"
#include "feathertalk_fpga_audio_bridge.h"

static rt_device_t s_device;
static uint8_t s_wire[262144];
static size_t s_wire_bytes;
static unsigned s_wire_calls;

int rt_kprintf(const char *format, ...)
{
    va_list args;
    int result;
    va_start(args, format);
    result = vprintf(format, args);
    va_end(args);
    return result;
}

rt_err_t rt_device_register(rt_device_t device, const char *name, rt_uint32_t flag)
{
    assert(device != NULL && strcmp(name, "sound1") == 0);
    s_device = device;
    device->flag = flag;
    return RT_EOK;
}

rt_err_t rt_device_init(rt_device_t device)
{
    rt_err_t result = RT_EOK;
    if (!(device->flag & RT_DEVICE_FLAG_ACTIVATED))
    {
        if (device->init != NULL)
            result = device->init(device);
        if (result == RT_EOK)
            device->flag |= RT_DEVICE_FLAG_ACTIVATED;
    }
    return result;
}

rt_err_t rt_device_open(rt_device_t device, rt_uint16_t oflag)
{
    rt_err_t result = RT_EOK;
    if (!(device->flag & RT_DEVICE_FLAG_ACTIVATED))
    {
        if (device->init != NULL)
            result = device->init(device);
        if (result != RT_EOK) return result;
        device->flag |= RT_DEVICE_FLAG_ACTIVATED;
    }
    device->open_flag = oflag;
    if (device->open != NULL)
        result = device->open(device, oflag);
    if (result == RT_EOK) device->ref_count++;
    return result;
}

rt_err_t rt_device_close(rt_device_t device)
{
    rt_err_t result = RT_EOK;
    if (device->ref_count > 0) device->ref_count--;
    if (device->close != NULL)
        result = device->close(device);
    device->open_flag = 0;
    return result;
}

rt_ssize_t rt_device_write(rt_device_t device, rt_off_t pos,
                           const void *buffer, rt_size_t size)
{
    if (device->ref_count == 0) return 0;
    return device->write(device, pos, buffer, size);
}

rt_err_t rt_device_control(rt_device_t device, int cmd, void *args)
{
    if (device->control == NULL) return -RT_ENOSYS;
    return device->control(device, cmd, args);
}

rt_device_t rt_device_find(const char *name)
{
    return strcmp(name, "sound1") == 0 ? s_device : NULL;
}

rt_err_t ft_fpga_audio_bridge_write_s24le(const rt_uint8_t *pcm,
                                          rt_size_t frames)
{
    size_t bytes = frames * FT_FPGA_AUDIO_FRAME_BYTES;
    assert(pcm != NULL && s_wire_bytes + bytes <= sizeof(s_wire));
    memcpy(s_wire + s_wire_bytes, pcm, bytes);
    s_wire_bytes += bytes;
    s_wire_calls++;
    return RT_EOK;
}

rt_err_t ft_fpga_audio_bridge_get_status(ft_fpga_audio_bridge_status_t *status)
{
    memset(status, 0, sizeof(*status));
    status->initialized = RT_TRUE;
    status->ready = RT_TRUE;
    status->spi_hz = 12000000U;
    return RT_EOK;
}

static void reset_capture(void)
{
    memset(s_wire, 0, sizeof(s_wire));
    s_wire_bytes = 0;
    s_wire_calls = 0;
}

static void configure(uint32_t rate, uint8_t bits, uint8_t channels)
{
    struct rt_audio_caps caps;
    memset(&caps, 0, sizeof(caps));
    caps.main_type = AUDIO_TYPE_OUTPUT;
    caps.sub_type = AUDIO_DSP_PARAM;
    caps.udata.config.samplerate = rate;
    caps.udata.config.samplebits = bits;
    caps.udata.config.channels = channels;
    assert(rt_device_control(s_device, AUDIO_CTL_CONFIGURE, &caps) == RT_EOK);
    reset_capture();
}

static void set_volume(uint8_t volume)
{
    struct rt_audio_caps caps;
    memset(&caps, 0, sizeof(caps));
    caps.main_type = AUDIO_TYPE_MIXER;
    caps.sub_type = AUDIO_MIXER_VOLUME;
    caps.udata.value = volume;
    assert(rt_device_control(s_device, AUDIO_CTL_CONFIGURE, &caps) == RT_EOK);
}

static void expect_bytes(const uint8_t *expected, size_t bytes)
{
    size_t index;
    assert(s_wire_bytes == bytes);
    for (index = 0; index < bytes; index++)
    {
        if (s_wire[index] != expected[index])
            fprintf(stderr, "wire[%u] actual=%02X expected=%02X\n",
                    (unsigned)index, s_wire[index], expected[index]);
    }
    assert(memcmp(s_wire, expected, bytes) == 0);
}

int main(void)
{
    static const uint8_t stereo16[] = {
        0x00, 0x00, 0x00, 0x40,
        0x00, 0x40, 0x00, 0xC0
    };
    static const uint8_t stereo16_expected[] = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x40,
        0x00, 0x00, 0x20, 0x00, 0x00, 0x00
    };
    static const uint8_t mono16[] = {0x00, 0x00, 0x00, 0x40};
    static const uint8_t stereo24[] = {
        0x56, 0x34, 0x12, 0xFE, 0xFF, 0xFF,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    static const uint8_t stereo24_expected[] = {
        0x56, 0x34, 0x12, 0xFE, 0xFF, 0xFF
    };
    static const uint8_t half_volume_expected[] = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x20
    };
    size_t index;

    assert(ft_fpga_audio_device_register() == RT_EOK);
    assert(s_device != NULL && rt_device_find("sound1") == s_device);
    assert(rt_device_open(s_device, RT_DEVICE_OFLAG_WRONLY) == RT_EOK);

    configure(48000U, 16U, 2U);
    set_volume(100U);
    assert(rt_device_write(s_device, 0, stereo16, sizeof(stereo16)) ==
           sizeof(stereo16));
    expect_bytes(stereo16_expected, sizeof(stereo16_expected));

    configure(16000U, 16U, 1U);
    assert(rt_device_write(s_device, 0, mono16, sizeof(mono16)) ==
           sizeof(mono16));
    assert(s_wire_bytes == 6U * FT_FPGA_AUDIO_FRAME_BYTES);
    for (index = 0; index < 6U; index++)
    {
        const uint8_t *frame = s_wire + index * FT_FPGA_AUDIO_FRAME_BYTES;
        assert(memcmp(frame, frame + 3U, 3U) == 0);
    }

    configure(96000U, 24U, 2U);
    assert(rt_device_write(s_device, 0, stereo24, sizeof(stereo24)) ==
           sizeof(stereo24));
    expect_bytes(stereo24_expected, sizeof(stereo24_expected));

    configure(96000U, 16U, 2U);
    set_volume(50U);
    assert(rt_device_write(s_device, 0, stereo16, sizeof(stereo16)) ==
           sizeof(stereo16));
    assert(s_wire_bytes == FT_FPGA_AUDIO_FRAME_BYTES);
    expect_bytes(half_volume_expected, sizeof(half_volume_expected));

    assert(rt_device_write(s_device, 0, stereo16, 3U) == -RT_EINVAL);
    assert(rt_device_close(s_device) == RT_EOK);
    puts("PASS: sound1 PCM16/24, mono/stereo, resampling, volume, frame alignment");
    return 0;
}
