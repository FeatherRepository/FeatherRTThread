#ifndef DRIVERS_AUDIO_H
#define DRIVERS_AUDIO_H
#include <rtthread.h>

#define AUDIO_CTL_GETCAPS 1
#define AUDIO_CTL_CONFIGURE 2
#define AUDIO_TYPE_OUTPUT 2
#define AUDIO_TYPE_MIXER 4
#define AUDIO_DSP_PARAM 0
#define AUDIO_MIXER_QUERY 0
#define AUDIO_MIXER_VOLUME 2
#define AUDIO_VOLUME_MAX 100U

struct rt_audio_configure
{
    rt_uint32_t samplerate;
    rt_uint16_t channels;
    rt_uint16_t samplebits;
};
struct rt_audio_caps
{
    int main_type;
    int sub_type;
    union
    {
        rt_uint32_t mask;
        int value;
        struct rt_audio_configure config;
    } udata;
};
#endif
