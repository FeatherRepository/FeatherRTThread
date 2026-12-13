#include <rtdevice.h>
#include <rtthread.h>
#include <rthw.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <drv_ipc.h>
#include <feathertalk/ipc_protocol.h>

#include "feathertalk_ipc.h"
#include "feathertalk_audio.h"
#include "feathertalk_player.h"
#include "feathertalk_wifi.h"
#include "bt_audio/bt_source_route.h"

/* M8.x: 音频通道选择持久化文件 (B+C 方案: UI 切换落盘, 重启恢复) */
#define FT_TRANSPORT_CFG_FILE "/flash/ft_transport.cfg"
#define FT_TRANSPORT_RESTORE_TIMEOUT_MS 60000
static void feathertalk_transport_restore_entry(void *param);

#define FEATHERTALK_REPORT_INTERVAL_MS 10000U

static rt_device_t g_ipc_rx = RT_NULL;
static rt_device_t g_ipc_tx = RT_NULL;
static rt_thread_t g_ipc_thread = RT_NULL;
static volatile rt_uint32_t g_local_status = 0;
static volatile rt_uint32_t g_peer_status = 0;
static volatile rt_uint32_t g_rx_count = 0;
static volatile rt_uint32_t g_tx_count = 0;
static volatile rt_uint32_t g_error_count = 0;
static volatile rt_uint32_t g_system_generation = 0;
static volatile rt_uint32_t g_quick_generation = 0;
static feathertalk_system_status_t g_system_status;
static feathertalk_quick_status_t g_quick_status;
static volatile rt_bool_t g_quick_command_pending = RT_FALSE;
static volatile rt_uint8_t g_quick_command_control;
static volatile rt_uint8_t g_quick_command_value;
static volatile rt_uint32_t g_quick_command_sequence;
static volatile rt_bool_t g_periodic_report_enabled = RT_TRUE;
static volatile rt_bool_t g_transport_user_override = RT_FALSE;   /* M8.x: 用户手动切过通道, 恢复线程让位 */

/* KWS 唤醒事件待发槽（与 quick_command 同一模式：调用方只投递，
 * IPC 线程是唯一的 rt_device_write 发出者——并发写会竞争失败）。
 * 命中受 5s 冷却限速，单槽合并（丢中间帧）可接受。 */
static volatile rt_bool_t g_kws_event_pending = RT_FALSE;
static volatile rt_uint8_t g_kws_event_label = 1;
static volatile rt_uint8_t g_kws_event_conf = 0;
static volatile rt_uint32_t g_kws_event_count = 0;

void feathertalk_ipc_post_kws_event(uint8_t label_id, uint8_t confidence_pct)
{
    rt_base_t level = rt_hw_interrupt_disable();
    g_kws_event_label = label_id;
    g_kws_event_conf = confidence_pct;
    g_kws_event_pending = RT_TRUE;
    rt_hw_interrupt_enable(level);
}

uint32_t feathertalk_ipc_get_kws_event_count(void)
{
    return g_kws_event_count;
}

void feathertalk_ipc_set_periodic_report_enabled(bool enabled)
{
    g_periodic_report_enabled = enabled ? RT_TRUE : RT_FALSE;
}

static void feathertalk_system_write_begin(void)
{
    g_system_generation++;
    rt_hw_dmb();
}

static void feathertalk_system_write_end(void)
{
    rt_hw_dmb();
    g_system_generation++;
}

static void feathertalk_system_update_heartbeat(const feathertalk_ipc_message_t *message)
{
    feathertalk_system_write_begin();
    g_system_status.m33_uptime_ms = message->uptime_ms;
    g_system_status.received_ms = rt_tick_get_millisecond();
    feathertalk_system_write_end();
}

static void feathertalk_system_update_status(const feathertalk_ipc_system_status_t *message)
{
    feathertalk_system_write_begin();
    g_system_status.sequence = message->sequence;
    g_system_status.received_ms = rt_tick_get_millisecond();
    g_system_status.unix_time = message->unix_time;
    g_system_status.battery_percent = message->battery_percent;
    g_system_status.network_state = message->network_state;
    g_system_status.signal_percent = message->signal_percent;
    g_system_status.flags = message->flags;
    feathertalk_system_write_end();
}

static void feathertalk_quick_update_status(const feathertalk_ipc_quick_status_t *message)
{
    g_quick_generation++;
    rt_hw_dmb();
    g_quick_status.sequence = message->sequence;
    g_quick_status.received_ms = rt_tick_get_millisecond();
    g_quick_status.capabilities = message->capabilities;
    g_quick_status.enabled = message->enabled;
    g_quick_status.connected = message->connected;
    g_quick_status.wifi_signal_percent = message->wifi_signal_percent;
    g_quick_status.brightness_percent = message->brightness_percent;
    g_quick_status.rotation = message->rotation;
    g_quick_status.last_control = message->last_control;
    g_quick_status.result = message->result;
    rt_hw_dmb();
    g_quick_generation++;
}

static rt_bool_t feathertalk_ipc_send_quick_command(rt_uint32_t sequence,
                                                    rt_uint8_t control,
                                                    rt_uint8_t value)
{
    edge_rc_frame_t frame;
    feathertalk_ipc_quick_command_t message;

    rt_memset(&frame, 0, sizeof(frame));
    rt_memset(&message, 0, sizeof(message));
    message.abi_version = FEATHERTALK_IPC_ABI_VERSION;
    message.message_id = FEATHERTALK_IPC_MSG_QUICK_COMMAND;
    message.sequence = sequence;
    message.control = control;
    message.value = value;
    rt_memcpy(frame.channel, &message, sizeof(message));
    frame.seq = sequence;
    if (rt_device_write(g_ipc_tx, 0, &frame, 1) != 1)
    {
        g_error_count++;
        return RT_FALSE;
    }
    g_tx_count++;
    return RT_TRUE;
}

static rt_bool_t feathertalk_ipc_send_kws_event(uint8_t label_id, uint8_t confidence_pct)
{
    edge_rc_frame_t frame;
    feathertalk_ipc_kws_event_t message;

    rt_memset(&frame, 0, sizeof(frame));
    rt_memset(&message, 0, sizeof(message));
    message.abi_version = FEATHERTALK_IPC_ABI_VERSION;
    message.message_id = FEATHERTALK_IPC_MSG_KWS_EVENT;
    message.uptime_ms = rt_tick_get_millisecond();
    message.label_id = label_id;
    message.confidence_pct = confidence_pct;
    rt_memcpy(frame.channel, &message, sizeof(message));
    if (rt_device_write(g_ipc_tx, 0, &frame, 1) != 1)
    {
        g_error_count++;
        return RT_FALSE;
    }
    g_tx_count++;
    return RT_TRUE;
}

static rt_bool_t feathertalk_ipc_reply(feathertalk_ipc_message_id_t message_id,
                                      rt_uint32_t sequence)
{
    edge_rc_frame_t frame;
    feathertalk_ipc_message_t message;

    rt_memset(&frame, 0, sizeof(frame));
    message.abi_version = FEATHERTALK_IPC_ABI_VERSION;
    message.message_id = (uint16_t)message_id;
    message.sequence = sequence;
    message.uptime_ms = rt_tick_get_millisecond();
    message.status = g_local_status | FEATHERTALK_STATUS_PEER_ONLINE;
    rt_memcpy(frame.channel, &message, sizeof(message));
    frame.seq = sequence;

    if (rt_device_write(g_ipc_tx, 0, &frame, 1) != 1)
    {
        g_error_count++;
        return RT_FALSE;
    }

    g_tx_count++;
    return RT_TRUE;
}

static void feathertalk_ipc_thread_entry(void *parameter)
{
    rt_uint32_t last_report_ms = 0;

    (void)parameter;
    rt_kprintf("[FeatherTalk M55] IPC responder ready\n");

    while (1)
    {
        edge_rc_frame_t frame;
        rt_uint32_t now = rt_tick_get_millisecond();

        while (rt_device_read(g_ipc_rx, 0, &frame, 1) == 1)
        {
            feathertalk_ipc_message_t message;
            feathertalk_ipc_message_id_t response_id;

            rt_memcpy(&message, frame.channel, sizeof(message));
            if (message.abi_version != FEATHERTALK_IPC_ABI_VERSION)
            {
                g_error_count++;
                continue;
            }

            if (message.message_id == FEATHERTALK_IPC_MSG_SYSTEM_STATUS)
            {
                feathertalk_ipc_system_status_t system_message;

                rt_memcpy(&system_message, frame.channel, sizeof(system_message));
                g_rx_count++;
                feathertalk_system_update_status(&system_message);
                continue;
            }

            if (message.message_id == FEATHERTALK_IPC_MSG_QUICK_STATUS)
            {
                feathertalk_ipc_quick_status_t quick_message;
                rt_memcpy(&quick_message, frame.channel, sizeof(quick_message));
                g_rx_count++;
                feathertalk_quick_update_status(&quick_message);
                continue;
            }

            if (message.message_id == FEATHERTALK_IPC_MSG_EVENT)
            {
                /* M33 process tracing (e.g. Bluetooth bring-up stages):
                   the numeric code travels in sequence/status. */
                g_rx_count++;
                rt_kprintf("[M33 evt %lu @%lums]\n",
                           (unsigned long)message.status,
                           (unsigned long)message.uptime_ms);
                continue;
            }

            if (message.message_id == FEATHERTALK_IPC_MSG_AUDIO_DB)
            {
                /* A0 音频门铃: 纯通知, 唤醒 audio_link consumer */
                extern void feathertalk_audio_doorbell(void);
                g_rx_count++;
                feathertalk_audio_doorbell();
                continue;
            }

            if (message.message_id == FEATHERTALK_IPC_MSG_HELLO)
            {
                response_id = FEATHERTALK_IPC_MSG_HELLO_ACK;
            }
            else if (message.message_id == FEATHERTALK_IPC_MSG_HEARTBEAT)
            {
                response_id = FEATHERTALK_IPC_MSG_HEARTBEAT_ACK;
            }
            else
            {
                continue;
            }

            g_rx_count++;
            g_peer_status = message.status;
            feathertalk_system_update_heartbeat(&message);
            (void)feathertalk_ipc_reply(response_id, message.sequence);
        }

        if (g_quick_command_pending)
        {
            rt_base_t level;
            rt_uint8_t control;
            rt_uint8_t value;
            rt_uint32_t sequence;
            level = rt_hw_interrupt_disable();
            control = g_quick_command_control;
            value = g_quick_command_value;
            sequence = g_quick_command_sequence;
            g_quick_command_pending = RT_FALSE;
            rt_hw_interrupt_enable(level);
            (void)feathertalk_ipc_send_quick_command(sequence, control, value);
        }

        if (g_kws_event_pending)
        {
            rt_base_t level;
            rt_uint8_t label;
            rt_uint8_t conf;
            level = rt_hw_interrupt_disable();
            label = g_kws_event_label;
            conf = g_kws_event_conf;
            g_kws_event_pending = RT_FALSE;
            rt_hw_interrupt_enable(level);
            if (feathertalk_ipc_send_kws_event(label, conf) == RT_TRUE)
            {
                g_kws_event_count++;
                rt_kprintf("[FeatherTalk M55] KWS 唤醒已通知 M33: label=%u conf=%u%% (第 %lu 次)\n",
                           (unsigned)label, (unsigned)conf,
                           (unsigned long)g_kws_event_count);
            }
        }

        if (g_periodic_report_enabled &&
            (now - last_report_ms) >= FEATHERTALK_REPORT_INTERVAL_MS)
        {
            rt_kprintf("[FeatherTalk M55] tx=%lu rx=%lu err=%lu local=0x%08lx peer=0x%08lx\n",
                       (unsigned long)g_tx_count,
                       (unsigned long)g_rx_count,
                       (unsigned long)g_error_count,
                       (unsigned long)g_local_status,
                       (unsigned long)g_peer_status);
            last_report_ms = now;
        }

        rt_thread_mdelay(5);
    }
}

static int feather_m55_status(int argc, char **argv)
{
    edge_ipc_device_stats_t tx_stats = {0};
    edge_ipc_device_stats_t rx_stats = {0};

    (void)argc;
    (void)argv;
    if (g_ipc_tx != RT_NULL)
    {
        (void)rt_device_control(g_ipc_tx, EDGE_IPC_CTRL_GET_STATS, &tx_stats);
    }
    if (g_ipc_rx != RT_NULL)
    {
        (void)rt_device_control(g_ipc_rx, EDGE_IPC_CTRL_GET_STATS, &rx_stats);
    }

    rt_kprintf("FeatherTalk M55 responder\n");
    rt_kprintf("  local/peer     : 0x%08lx/0x%08lx\n",
               (unsigned long)g_local_status,
               (unsigned long)g_peer_status);
    rt_kprintf("  app tx/rx/err  : %lu/%lu/%lu\n",
               (unsigned long)g_tx_count,
               (unsigned long)g_rx_count,
               (unsigned long)g_error_count);
    rt_kprintf("  driver tx/rx   : %lu/%lu\n",
               (unsigned long)tx_stats.tx_ok,
               (unsigned long)rx_stats.rx_ok);
    rt_kprintf("  system seq/time: %lu/%lu flags=0x%02x battery=%u network=%u\n",
               (unsigned long)g_system_status.sequence,
               (unsigned long)g_system_status.unix_time,
               g_system_status.flags,
               g_system_status.battery_percent,
               g_system_status.network_state);
    rt_kprintf("  quick seq/caps : %lu/0x%02x enabled=0x%02x connected=0x%02x "
               "wifi-signal=%u brightness=%u rotation=%u result=%u\n",
               (unsigned long)g_quick_status.sequence,
               g_quick_status.capabilities, g_quick_status.enabled,
               g_quick_status.connected, g_quick_status.wifi_signal_percent,
               g_quick_status.brightness_percent, g_quick_status.rotation,
               g_quick_status.result);
    return 0;
}
MSH_CMD_EXPORT(feather_m55_status, Show FeatherTalk M55 IPC status);

static const char *feathertalk_quick_result_name(uint8_t result)
{
    switch (result)
    {
    case FEATHERTALK_QUICK_RESULT_NONE:        return "none";
    case FEATHERTALK_QUICK_RESULT_OK:          return "ok";
    case FEATHERTALK_QUICK_RESULT_UNAVAILABLE: return "unavailable";
    case FEATHERTALK_QUICK_RESULT_INVALID:     return "invalid";
    case FEATHERTALK_QUICK_RESULT_FAILED:      return "failed";
    case FEATHERTALK_QUICK_RESULT_PENDING:     return "pending";
    default:                                   return "unknown";
    }
}

static int bt_status(int argc, char **argv)
{
    feathertalk_quick_status_t status;

    (void)argc;
    (void)argv;
    if (feathertalk_ipc_get_quick_status(&status) != RT_EOK)
    {
        rt_kprintf("bt_status: no M33 quick status received yet\n");
        return 0;
    }

    rt_kprintf("Bluetooth (M33 host, IPC quick seq=%lu age=%lums):\n",
               (unsigned long)status.sequence,
               (unsigned long)(rt_tick_get_millisecond() - status.received_ms));
    rt_kprintf("  available : %s\n",
               (status.capabilities & FEATHERTALK_QUICK_CAP_BLUETOOTH) != 0U ?
               "yes" : "no");
    rt_kprintf("  enabled   : %s\n",
               (status.enabled & FEATHERTALK_QUICK_CAP_BLUETOOTH) != 0U ?
               "yes (host enabled; not a live HCI probe)" : "no");
    rt_kprintf("  connected : %s\n",
               (status.connected & FEATHERTALK_QUICK_CAP_BLUETOOTH) != 0U ?
               "yes" : "no");
    rt_kprintf("  last cmd  : control=%u result=%s\n",
               status.last_control,
               feathertalk_quick_result_name(status.result));
    return 0;
}
MSH_CMD_EXPORT(bt_status, Show Bluetooth state reported by M33 over IPC);

static int bt_on(int argc, char **argv)
{
    int rc;

    (void)argc;
    (void)argv;
    rc = feathertalk_ipc_set_quick_control(FEATHERTALK_QUICK_BLUETOOTH, 1U);
    rt_kprintf("bt_on: quick command %s (check bt_status in a few seconds)\n",
               (rc == RT_EOK) ? "queued" : "rejected (busy)");
    return 0;
}
MSH_CMD_EXPORT(bt_on, Ask M33 to start the Bluetooth host);

static int bt_off(int argc, char **argv)
{
    int rc;

    (void)argc;
    (void)argv;
    rc = feathertalk_ipc_set_quick_control(FEATHERTALK_QUICK_BLUETOOTH, 0U);
    rt_kprintf("bt_off: quick command %s (check bt_status until off and result=ok)\n",
               (rc == RT_EOK) ? "queued" : "rejected (busy)");
    return 0;
}
MSH_CMD_EXPORT(bt_off, Ask M33 to stop the Bluetooth host);

static int bt_bcast_start(int argc, char **argv)
{
    int rc;

    (void)argc;
    (void)argv;
    rc = feathertalk_ipc_set_quick_control(FEATHERTALK_QUICK_BT_LE_ROLE, 2U);
    rt_kprintf("bt_bcast_start: quick command %s (check bt_status / serial logs)\n",
               (rc == RT_EOK) ? "queued" : "rejected (busy)");
    return 0;
}
MSH_CMD_EXPORT(bt_bcast_start, Ask M33 to start Auracast broadcast source (M8.2));

static int bt_bcast_stop(int argc, char **argv)
{
    int rc;

    (void)argc;
    (void)argv;
    rc = feathertalk_ipc_set_quick_control(FEATHERTALK_QUICK_BT_LE_ROLE, 0U);
    rt_kprintf("bt_bcast_stop: quick command %s\n",
               (rc == RT_EOK) ? "queued" : "rejected (busy)");
    return 0;
}
MSH_CMD_EXPORT(bt_bcast_stop, Ask M33 to stop Auracast broadcast source);

/* M8.x: LE 优先配对模式 —— 以 LE-only 形态配对 (手机发现 ASCS 并建立
 * LE 音频关系), 配对完成后用 bt_dual_mode 切回双模 */
static int bt_pairing_mode(int argc, char **argv)
{
    int rc;

    (void)argc;
    (void)argv;
    rc = feathertalk_ipc_set_quick_control(FEATHERTALK_QUICK_BT_LE_ROLE, 3U);
    rt_kprintf("bt_pairing_mode: LE-only pairing %s (delete phone pairing, then re-pair)\n",
               (rc == RT_EOK) ? "queued" : "rejected (busy)");
    return 0;
}
MSH_CMD_EXPORT(bt_pairing_mode, Ask M33 to enter LE-only pairing mode);

static int bt_dual_mode(int argc, char **argv)
{
    int rc;

    (void)argc;
    (void)argv;
    rc = feathertalk_ipc_set_quick_control(FEATHERTALK_QUICK_BT_LE_ROLE, 1U);
    rt_kprintf("bt_dual_mode: back to dual-mode %s\n",
               (rc == RT_EOK) ? "queued" : "rejected (busy)");
    return 0;
}
MSH_CMD_EXPORT(bt_dual_mode, Ask M33 to return to dual-mode operation);

/* M8.x 音频通道手动切换: bt_transport <0|1|2> (0=双模 1=仅LE 2=仅经典)。
 * 与 UI 音频通道行走同一条 IPC 路径, 供无 UI 调试/验证用 */
static int bt_transport(int argc, char **argv)
{
    int rc;

    if (argc != 2)
    {
        rt_kprintf("usage: bt_transport <0|1|2>  (0=dual 1=LE-only 2=classic-only)\n");
        return -1;
    }
    rc = feathertalk_ipc_set_quick_control(FEATHERTALK_QUICK_BT_TRANSPORT,
                                           (uint8_t)atoi(argv[1]));
    rt_kprintf("bt_transport %s: %s\n", argv[1],
               (rc == RT_EOK) ? "queued" : "rejected (busy)");
    return 0;
}
MSH_CMD_EXPORT(bt_transport, Set audio transport: 0=dual 1=LE-only 2=classic-only);

int feathertalk_ipc_start(void)
{
    rt_err_t result;

    if (g_ipc_thread != RT_NULL)
    {
        return RT_EOK;
    }

    result = edge_ipc_device_register();
    if (result != RT_EOK)
    {
        return result;
    }

    g_ipc_rx = edge_ipc_device_find(EDGE_IPC0_DEVICE_NAME);
    g_ipc_tx = edge_ipc_device_find(EDGE_IPC1_DEVICE_NAME);
    if (g_ipc_rx == RT_NULL || g_ipc_tx == RT_NULL)
    {
        return -RT_ENOSYS;
    }

    result = rt_device_open(g_ipc_rx, RT_DEVICE_OFLAG_RDWR);
    if (result != RT_EOK)
    {
        return result;
    }
    result = rt_device_open(g_ipc_tx, RT_DEVICE_OFLAG_RDWR);
    if (result != RT_EOK)
    {
        rt_device_close(g_ipc_rx);
        return result;
    }

    g_local_status = FEATHERTALK_STATUS_M55_READY | FEATHERTALK_STATUS_IPC_READY;
    g_ipc_thread = rt_thread_create("ft_m55",
                                    feathertalk_ipc_thread_entry,
                                    RT_NULL,
                                    2048,
                                    18,
                                    10);
    if (g_ipc_thread == RT_NULL)
    {
        return -RT_ENOMEM;
    }

    rt_thread_startup(g_ipc_thread);

    /* M8.x (B+C): 音频通道选择恢复 —— 等 M33 蓝牙就绪 (有界) 后把
     * 上次保存的通道发给 M33 应用。独立线程, 不阻塞 IPC 主循环 */
    {
        rt_thread_t t = rt_thread_create("ft_tcfg",
                                         feathertalk_transport_restore_entry,
                                         RT_NULL, 1024, 20, 10);
        if (t != RT_NULL) rt_thread_startup(t);
    }
    return RT_EOK;
}

/* 启动恢复: 等 M33 蓝牙 enabled (最多 60s), 读文件应用保存的通道 */
static void feathertalk_transport_restore_entry(void *param)
{
    uint8_t rec[2] = {0, 0};
    int fd;
    (void)param;
    rt_thread_mdelay(3000);   /* 等 /flash 挂载 */
    fd = open(FT_TRANSPORT_CFG_FILE, O_RDONLY | O_BINARY, 0);
    if (fd < 0) return;   /* 无保存记录: 用默认 (经典) */
    if (read(fd, rec, 2) != 2 || rec[0] > 2 || rec[1] != (uint8_t)(0x5A ^ rec[0]))
    {
        close(fd);
        return;
    }
    close(fd);
    /* 等 M33 蓝牙就绪 (quick status enabled 位); 用户手动切换则让位 */
    for (int i = 0; i < FT_TRANSPORT_RESTORE_TIMEOUT_MS / 500; i++)
    {
        if (g_transport_user_override) return;
        feathertalk_quick_status_t st;
        if (feathertalk_ipc_get_quick_status(&st) == RT_EOK &&
            (st.enabled & FEATHERTALK_QUICK_CAP_BLUETOOTH))
        {
            break;
        }
        rt_thread_mdelay(500);
    }
    if (g_transport_user_override) return;
    rt_kprintf("[IPC] restore audio transport %u (saved)\n", rec[0]);
    (void)feathertalk_ipc_set_quick_control(FEATHERTALK_QUICK_BT_TRANSPORT, rec[0]);
}

void feathertalk_ipc_set_lvgl_ready(void)
{
    g_local_status |= FEATHERTALK_STATUS_LVGL_READY;
}

int feathertalk_ipc_get_system_status(feathertalk_system_status_t *status)
{
    rt_uint32_t before;
    rt_uint32_t after;

    if (status == RT_NULL)
    {
        return -RT_EINVAL;
    }

    do
    {
        before = g_system_generation;
        if ((before & 1U) != 0U)
        {
            continue;
        }
        rt_hw_dmb();
        *status = g_system_status;
        rt_hw_dmb();
        after = g_system_generation;
    }
    while ((before != after) || ((after & 1U) != 0U));

    {
        ft_wifi_radio_t radio;
        feathertalk_wifi_radio(&radio);
        if (radio.available) {
            status->flags |= FEATHERTALK_SYSTEM_NETWORK_PRESENT;
            status->network_state = radio.ready ? FEATHERTALK_NETWORK_CONNECTED :
                (radio.associated || radio.busy) ? FEATHERTALK_NETWORK_CONNECTING :
                FEATHERTALK_NETWORK_DISCONNECTED;
            status->signal_percent = radio.associated ? radio.signal : FEATHERTALK_SYSTEM_VALUE_UNKNOWN;
        }
    }
    return (status->sequence != 0U) ? RT_EOK : -RT_EEMPTY;
}

int feathertalk_ipc_get_quick_status(feathertalk_quick_status_t *status)
{
    rt_uint32_t before;
    rt_uint32_t after;
    if (status == RT_NULL) return -RT_EINVAL;
    do
    {
        before = g_quick_generation;
        if ((before & 1U) != 0U) continue;
        rt_hw_dmb();
        *status = g_quick_status;
        rt_hw_dmb();
        after = g_quick_generation;
    }
    while ((before != after) || ((after & 1U) != 0U));
    {
        ft_wifi_radio_t radio;
        feathertalk_wifi_radio(&radio);
        /* M33 owns BT/rotation; replace only the locally owned Wi-Fi fields. */
        status->capabilities &= ~FEATHERTALK_QUICK_CAP_WIFI;
        status->enabled &= ~FEATHERTALK_QUICK_CAP_WIFI;
        status->connected &= ~FEATHERTALK_QUICK_CAP_WIFI;
        status->wifi_signal_percent = FEATHERTALK_SYSTEM_VALUE_UNKNOWN;
        if (radio.available) {
            status->capabilities |= FEATHERTALK_QUICK_CAP_WIFI;
            if (radio.enabled) status->enabled |= FEATHERTALK_QUICK_CAP_WIFI;
            if (radio.associated) status->connected |= FEATHERTALK_QUICK_CAP_WIFI;
            if (radio.associated) status->wifi_signal_percent = radio.signal;
            return RT_EOK;
        }
    }
    return status->sequence != 0U ? RT_EOK : -RT_EEMPTY;
}

int feathertalk_ipc_get_bt_source(ft_bt_source_shared_t *snapshot)
{
    ft_bt_source_shared_t copy;
    const uint32_t invalidate_size =
        (sizeof(ft_bt_source_shared_t) + 31U) & ~31U;

    if (snapshot == RT_NULL) return -RT_EINVAL;
    for (uint32_t retry = 0U; retry < 3U; retry++)
    {
        uint32_t before;
        uint32_t after;
        FT_BT_SOURCE_DCACHE_INVALID((void *)FT_BT_SOURCE, invalidate_size);
        before = FT_BT_SOURCE->sequence;
        if ((before & 1U) != 0U) continue;
        rt_hw_dmb();
        memcpy(&copy, (const void *)FT_BT_SOURCE, sizeof(copy));
        rt_hw_dmb();
        after = FT_BT_SOURCE->sequence;
        if (before != after || (after & 1U) != 0U) continue;
        if (copy.magic != FT_BT_SOURCE_MAGIC ||
            copy.version != FT_BT_SOURCE_VERSION ||
            copy.count > FT_BT_SOURCE_MAX_DEVICES) return -RT_EEMPTY;
        *snapshot = copy;
        return RT_EOK;
    }
    return -RT_EBUSY;
}

int feathertalk_ipc_bt_source_action(uint8_t value)
{
    return feathertalk_ipc_set_quick_control(FEATHERTALK_QUICK_BT_SOURCE_ACTION,
                                             value);
}

int feathertalk_ipc_set_quick_control(uint8_t control, uint8_t value)
{
    rt_base_t level;
    if (control >= FEATHERTALK_QUICK_COUNT) return -RT_EINVAL;
    if (control == FEATHERTALK_QUICK_BLUETOOTH && value > 1U) return -RT_EINVAL;
    if (control == FEATHERTALK_QUICK_WIFI) {
        if (value > 1U) return -RT_EINVAL;
        return feathertalk_wifi_enable(value != 0U);
    }
    /* M8.x: 音频通道选择持久化 (B+C 方案) —— UI/msh 切通道时落盘,
     * 启动恢复线程在 M33 蓝牙就绪后自动应用 */
    if (control == FEATHERTALK_QUICK_BT_TRANSPORT) {
        g_transport_user_override = RT_TRUE;   /* 用户手动切换: 恢复线程让位 */
        int fd = open(FT_TRANSPORT_CFG_FILE, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666);
        if (fd >= 0) {
            uint8_t rec[2] = { value, (uint8_t)(0x5A ^ value) };  /* 值 + 校验字节 */
            (void)write(fd, rec, 2);
            close(fd);
        }
    }
    level = rt_hw_interrupt_disable();
    if (g_quick_command_pending)
    {
        rt_hw_interrupt_enable(level);
        return -RT_EBUSY;
    }
    g_quick_command_control = control;
    g_quick_command_value = value;
    g_quick_command_sequence++;
    if (g_quick_command_sequence == 0U) g_quick_command_sequence = 1U;
    g_quick_command_pending = RT_TRUE;
    rt_hw_interrupt_enable(level);
    return RT_EOK;
}

static void bt_source_print_status(void)
{
    static const char *const states[] = {
        "closed", "connecting", "open", "playing", "error"
    };
    ft_bt_source_shared_t source;
    int rc = feathertalk_ipc_get_bt_source(&source);

    if (rc != RT_EOK)
    {
        rt_kprintf("bt source: snapshot unavailable rc=%d\n", rc);
        return;
    }
    rt_kprintf("bt source: state=%s scan=%s devices=%lu input=%s\n",
               source.state < sizeof(states) / sizeof(states[0]) ?
               states[source.state] : "unknown",
               source.scan_active ? "on" : "off",
               (unsigned long)source.count,
               ft_bt_source_input_name(ft_bt_source_input_get()));
    if ((source.peer_flags & FT_BT_SOURCE_FLAG_CONNECTED) != 0U)
        rt_kprintf("  peer: %02X:%02X:%02X:%02X:%02X:%02X\n",
                   source.peer[0], source.peer[1], source.peer[2],
                   source.peer[3], source.peer[4], source.peer[5]);
    for (uint32_t i = 0; i < source.count; i++)
    {
        const ft_bt_source_device_t *device = &source.devices[i];
        rt_kprintf("  [%lu] %s %02X:%02X:%02X:%02X:%02X:%02X%s%s\n",
                   (unsigned long)i,
                   device->name_len ? device->name : "(unnamed)",
                   device->addr[0], device->addr[1], device->addr[2],
                   device->addr[3], device->addr[4], device->addr[5],
                   (device->flags & FT_BT_SOURCE_FLAG_AUDIO) ? " audio" : "",
                   (device->flags & FT_BT_SOURCE_FLAG_CONNECTED) ? " connected" : "");
    }
}

static int feather_bt_source(int argc, char **argv)
{
    uint8_t value;
    int rc;

    if (argc < 2 || strcmp(argv[1], "status") == 0)
    {
        bt_source_print_status();
        return 0;
    }
    if (strcmp(argv[1], "role") == 0)
    {
        uint8_t role;
        if (argc < 3) return -1;
        if (strcmp(argv[2], "source") == 0) role = 1U;
        else if (strcmp(argv[2], "sink") == 0) role = 0U;
        else return -1;
        rc = feathertalk_ipc_set_quick_control(FEATHERTALK_QUICK_BT_A2DP_ROLE,
                                                role);
        rt_kprintf("bt source role %s: %s\n", argv[2],
                   rc == RT_EOK ? "queued" : "rejected");
        return rc == RT_EOK ? 0 : -1;
    }
    if (strcmp(argv[1], "input") == 0)
    {
        ft_bt_source_input_t input;
        if (argc < 3) return -1;
        if (strcmp(argv[2], "usb") == 0) input = FT_BT_SOURCE_INPUT_USB;
        else if (strcmp(argv[2], "player") == 0) input = FT_BT_SOURCE_INPUT_PLAYER;
        else return -1;
        (void)ft_player_set_output(input == FT_BT_SOURCE_INPUT_PLAYER ?
                                   FT_PLAYER_OUTPUT_BT_A2DP :
                                   ft_audio_get_output_device() == FT_AUDIO_OUTPUT_FPGA_I2S ?
                                   FT_PLAYER_OUTPUT_FPGA_I2S :
                                   ft_audio_get_output_device() == FT_AUDIO_OUTPUT_SMARTIO_I2S ?
                                   FT_PLAYER_OUTPUT_SMARTIO_I2S :
                                   FT_PLAYER_OUTPUT_SPEAKER);
        ft_bt_source_input_set(input);
        rt_kprintf("bt source input %s (player output %s)\n", argv[2],
                   input == FT_BT_SOURCE_INPUT_PLAYER ? "bt" : "speaker");
        return 0;
    }
    if (strcmp(argv[1], "scan") == 0)
        value = FEATHERTALK_BT_SOURCE_ACTION_SCAN;
    else if (strcmp(argv[1], "disconnect") == 0)
        value = FEATHERTALK_BT_SOURCE_ACTION_DISCONNECT;
    else if (strcmp(argv[1], "connect") == 0)
    {
        if (argc < 3) return -1;
        unsigned long index = strtoul(argv[2], RT_NULL, 0);
        if (index >= FT_BT_SOURCE_MAX_DEVICES) return -1;
        value = (uint8_t)(FEATHERTALK_BT_SOURCE_ACTION_CONNECT | index);
    }
    else
    {
        rt_kprintf("usage: feather_bt_source [status|role source|sink|input usb|player|scan|connect <n>|disconnect]\n");
        return -1;
    }
    rc = feathertalk_ipc_bt_source_action(value);
    rt_kprintf("bt source action 0x%02x: %s (%d)\n",
               value, rc == RT_EOK ? "queued" : "rejected", rc);
    return rc == RT_EOK ? 0 : -1;
}
MSH_CMD_EXPORT_ALIAS(feather_bt_source, feather_bt_source,
                     M33 A2DP source scan/connect/disconnect/status);
