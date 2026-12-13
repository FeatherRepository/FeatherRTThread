#ifndef RTTHREAD_H
#define RTTHREAD_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdarg.h>

typedef int rt_err_t;
typedef int32_t rt_int32_t;
typedef int16_t rt_int16_t;
typedef int64_t rt_int64_t;
typedef uint32_t rt_uint32_t;
typedef uint64_t rt_uint64_t;
typedef uint16_t rt_uint16_t;
typedef uint8_t rt_uint8_t;
typedef int32_t rt_off_t;
typedef int32_t rt_ssize_t;
typedef size_t rt_size_t;
typedef uint8_t rt_bool_t;

#define RT_NULL NULL
#define RT_TRUE 1U
#define RT_FALSE 0U
#define RT_EOK 0
#define RT_ERROR 1
#define RT_EINVAL 22
#define RT_ENOSYS 38
#define RT_EIO 5
#define RT_EBUSY 16
#define RT_DEVICE_FLAG_WRONLY 0x02U
#define RT_DEVICE_FLAG_ACTIVATED 0x100U
#define RT_DEVICE_OFLAG_WRONLY 0x02U
#define RT_Device_Class_Sound 1
#define RT_UNUSED(value) ((void)(value))
#define rt_memset memset

int rt_kprintf(const char *format, ...);
#endif
