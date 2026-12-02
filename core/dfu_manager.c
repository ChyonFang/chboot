#include "chboot_config.h"
#include "chboot_port.h"
#include "chboot_transport.h"

#define MAX_CHANNELS 8U
#define POLL_COMPLETE 2

const chboot_link_ops_t *chboot_builtin_link(uint8_t channel);
const chboot_proto_ops_t *chboot_builtin_usb_proto(void);
void chboot_notify_dfu_state(chboot_dfu_state_t state);
void chboot_notify_error(chboot_err_t err);
void chboot_register_board_channels(void);

typedef struct {
    const chboot_link_ops_t *link;
    const chboot_proto_ops_t *proto;
    bool opened;
    bool ready;
} channel_t;

static channel_t channels[MAX_CHANNELS];
static size_t channel_count;
static chboot_dfu_state_t state;
static bool running;

void chboot_dfu_report_state(chboot_dfu_state_t next)
{
    if (running && next == CHBOOT_DFU_RECEIVING &&
        (state == CHBOOT_DFU_WAITING || state == CHBOOT_DFU_ERROR)) {
        state = CHBOOT_DFU_CONNECTED;
        chboot_notify_dfu_state(state);
    }
    if (state != next) {
        state = next;
        chboot_notify_dfu_state(state);
    }
}

chboot_err_t chboot_channel_bind(const chboot_link_ops_t *link, const chboot_proto_ops_t *proto)
{
    size_t i;

    if (link == NULL || proto == NULL || link->send == NULL || link->recv == NULL ||
        proto->poll == NULL) {
        return CHBOOT_ERR_PARAM;
    }
    if (running) {
        return CHBOOT_ERR_STATE;
    }
    for (i = 0U; i < channel_count; ++i) {
        if (channels[i].link == link) {
            return channels[i].proto == proto ? CHBOOT_OK : CHBOOT_ERR_STATE;
        }
    }
    if (channel_count == MAX_CHANNELS) {
        return CHBOOT_ERR_NO_MEM;
    }
    channels[channel_count++] = (channel_t){.link = link, .proto = proto};
    return CHBOOT_OK;
}

void chboot_dfu_reset_channels(void)
{
    size_t i;
    size_t j;

    for (i = 0U; i < channel_count; ++i) {
        if (!channels[i].opened) {
            continue;
        }
        for (j = 0U; j < i; ++j) {
            if (channels[j].opened && channels[j].proto == channels[i].proto) {
                break;
            }
        }
        if (j == i && channels[i].proto->reset != NULL) {
            channels[i].proto->reset(channels[i].proto->proto_ctx);
        }
        if (channels[i].link->deinit != NULL) {
            channels[i].link->deinit(channels[i].link->ctx);
        }
    }
    channel_count = 0U;
    running = false;
    chboot_dfu_report_state(CHBOOT_DFU_IDLE);
}

static void bind_builtin_channels(void)
{
#if CHBOOT_TRANS_UART_ENABLE
#if CHBOOT_TRANS_UART_PROTOCOL == 1
    (void)chboot_channel_bind(chboot_builtin_link(CHBOOT_CHANNEL_UART), &g_chboot_proto_ymodem);
#else
    (void)chboot_channel_bind(chboot_builtin_link(CHBOOT_CHANNEL_UART), &g_chboot_proto_dfu);
#endif
#endif
#if CHBOOT_TRANS_USB_ENABLE
#if CHBOOT_TRANS_USB_CLASS == 0
    const chboot_proto_ops_t *usb_proto = &g_chboot_proto_dfu;
#else
    const chboot_proto_ops_t *usb_proto = chboot_builtin_usb_proto();
#endif
    (void)chboot_channel_bind(chboot_builtin_link(CHBOOT_CHANNEL_USB), usb_proto);
#endif
#if CHBOOT_TRANS_BLE_ENABLE
    (void)chboot_channel_bind(chboot_builtin_link(CHBOOT_CHANNEL_BLE), &g_chboot_proto_dfu);
#endif
}

static chboot_err_t open_channels(void)
{
    chboot_err_t err = CHBOOT_ERR_UNSUPPORTED;
    bool ready = false;
    size_t i;

    for (i = 0U; i < channel_count; ++i) {
        channel_t *channel = &channels[i];
        const chboot_link_ops_t *link = channel->link;
        const chboot_proto_ops_t *proto = channel->proto;
        int ret = link->init == NULL ? CHBOOT_OK : link->init(link->ctx);

        if (ret == CHBOOT_OK) {
            channel->opened = true;
            ret = proto->init == NULL ? CHBOOT_OK : proto->init(link, proto->proto_ctx);
        }
        if (ret == CHBOOT_OK) {
            channel->ready = true;
            ready = true;
        } else if (ret != CHBOOT_ERR_UNSUPPORTED) {
            err = ret < 0 ? (chboot_err_t)ret : CHBOOT_ERR_IO;
            chboot_notify_error(err);
        }
        chboot_port_wdg_feed();
    }
    return ready ? CHBOOT_OK : err;
}

static chboot_err_t poll_channels(uint32_t idle_timeout_ms)
{
    uint32_t last_activity = chboot_port_get_tick_ms();
    bool usb_ready = false;
    bool activity;
    size_t i;
    int ret;

    for (i = 0U; i < channel_count; ++i) {
        if (channels[i].ready && channels[i].link->channel == CHBOOT_CHANNEL_USB) {
            usb_ready = true;
            break;
        }
    }
    for (;;) {
        activity = false;
        for (i = 0U; i < channel_count; ++i) {
            const channel_t *channel = &channels[i];

            if (!channel->ready) {
                continue;
            }
            ret = channel->proto->poll(channel->link, channel->proto->proto_ctx);
            chboot_port_wdg_feed();
            if (ret < 0 && ret != CHBOOT_ERR_TIMEOUT) {
                chboot_notify_error((chboot_err_t)ret);
                continue;
            }
            if (ret > 0) {
                if (state == CHBOOT_DFU_WAITING) {
                    chboot_dfu_report_state(CHBOOT_DFU_CONNECTED);
                }
                activity = true;
            }
            if (ret == POLL_COMPLETE) {
                return CHBOOT_OK;
            }
        }
        if (activity) {
            last_activity = chboot_port_get_tick_ms();
        } else if (idle_timeout_ms != 0U && chboot_port_get_tick_ms() - last_activity >= idle_timeout_ms) {
            return CHBOOT_ERR_TIMEOUT;
        } else if (!usb_ready) {
            chboot_port_delay_ms(1U);
        }
    }
}

chboot_err_t chboot_dfu_run_preferred(uint32_t idle_timeout_ms, uint8_t preferred)
{
    chboot_err_t err;
    size_t i;

    if (running) {
        return CHBOOT_ERR_STATE;
    }
    bind_builtin_channels();
    chboot_register_board_channels();
    if (preferred != CHBOOT_CHANNEL_ANY) {
        for (i = 1U; i < channel_count && channels[0].link->channel != preferred; ++i) {
            if (channels[i].link->channel == preferred) {
                channel_t first = channels[0];

                channels[0] = channels[i];
                channels[i] = first;
                break;
            }
        }
    }
    running = true;
    chboot_dfu_report_state(CHBOOT_DFU_WAITING);
    err = open_channels();
    if (err == CHBOOT_OK) {
        err = poll_channels(idle_timeout_ms);
    }
    if (err != CHBOOT_OK && err != CHBOOT_ERR_TIMEOUT && err != CHBOOT_ERR_UNSUPPORTED) {
        chboot_dfu_report_state(CHBOOT_DFU_ERROR);
    }
    chboot_dfu_reset_channels();
    return err;
}

chboot_err_t chboot_dfu_run(uint32_t idle_timeout_ms)
{
    return chboot_dfu_run_preferred(idle_timeout_ms, CHBOOT_CHANNEL_ANY);
}
