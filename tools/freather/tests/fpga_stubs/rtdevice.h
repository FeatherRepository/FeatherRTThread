#ifndef RTDEVICE_H
#define RTDEVICE_H
#include <rtthread.h>

/* The FeatherTalk_M55 firmware does not enable RT_USING_DEVICE_OPS, so the
 * kernel calls the per-device function pointers. The host stubs mirror that
 * layout to exercise the same production code path. */
struct rt_device;
typedef struct rt_device *rt_device_t;
struct rt_device
{
    int type;
    rt_uint32_t flag;
    rt_uint16_t open_flag;
    rt_uint8_t ref_count;
    rt_err_t (*init)(rt_device_t device);
    rt_err_t (*open)(rt_device_t device, rt_uint16_t oflag);
    rt_err_t (*close)(rt_device_t device);
    rt_ssize_t (*read)(rt_device_t device, rt_off_t pos, void *buffer, rt_size_t size);
    rt_ssize_t (*write)(rt_device_t device, rt_off_t pos, const void *buffer, rt_size_t size);
    rt_err_t (*control)(rt_device_t device, int cmd, void *args);
    void *user_data;
};

rt_err_t rt_device_register(rt_device_t device, const char *name, rt_uint32_t flag);
rt_err_t rt_device_init(rt_device_t device);
rt_err_t rt_device_open(rt_device_t device, rt_uint16_t oflag);
rt_err_t rt_device_close(rt_device_t device);
rt_ssize_t rt_device_write(rt_device_t device, rt_off_t pos, const void *buffer, rt_size_t size);
rt_err_t rt_device_control(rt_device_t device, int cmd, void *args);
rt_device_t rt_device_find(const char *name);
#endif
