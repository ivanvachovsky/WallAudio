/* The recorder for the music gaps (Ivan, Dec 27). Watches the way of the data through the box, link by link, and writes down
   which one stopped: radio -> network software -> music. It changes nothing. Light on purpose: no task, no socket, no flash;
   a time stamp for each packet, a look four times a second from the level task, and one tiny ping a second to the router. */
#include <string.h>
#include "zamp.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_wifi.h"
#include "esp_private/wifi.h"
#include "esp_heap_caps.h"
#include "lwip/tcpip.h"
#include "lwip/raw.h"
#include "lwip/icmp.h"
#include "lwip/inet_chksum.h"
#include "lwip/ip4.h"
#include "zcore.h"

static const char *TAG = "netwatch";
#define ID 0x5A57
#define NOW() ((uint32_t)xTaskGetTickCount() * portTICK_PERIOD_MS)

/* time stamps, ms since the start */
static volatile uint32_t s_to_us, s_to_all;       /* the radio handed over a packet for this box / for everybody */
static volatile uint32_t s_alive;                 /* the network software did a job for us */
static volatile uint32_t s_pong, s_music;         /* the router answered / music arrived */
static volatile uint32_t s_n_us;                  /* packets for this box */
static volatile uint32_t s_sent_at, s_rtt_max, s_rtt_sum, s_got, s_sent, s_send_err;
static volatile uint16_t s_seq;
static volatile bool s_ping;
static esp_netif_t *s_netif;
static struct raw_pcb *s_pcb;
static ip_addr_t s_gw;
static bool s_up;

/* in the Wi-Fi task, for every packet: a time stamp, nothing else */
static esp_err_t rx(void *buffer, uint16_t len, void *eb)
{
    if (((const uint8_t *)buffer)[0] & 1) s_to_all = NOW(); else { s_to_us = NOW(); s_n_us++; }
    return esp_netif_receive(s_netif, buffer, len, eb);
}

void sendspin_data_in(void) { s_music = NOW(); }

static uint8_t pong(void *arg, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *from)
{
    const struct ip_hdr *ih = p->payload;
    const uint16_t hl = IPH_HL_BYTES(ih);
    struct icmp_echo_hdr e;
    if (pbuf_copy_partial(p, &e, sizeof(e), hl) != sizeof(e) || ICMPH_TYPE(&e) != ICMP_ER || e.id != ID) return 0;
    const uint32_t now = NOW(); s_pong = now;
    if (e.seqno == s_seq) { const uint32_t d = now - s_sent_at; s_got++; s_rtt_sum += d; if (d > s_rtt_max) s_rtt_max = d; }
    pbuf_free(p);
    return 1;
}

/* in the network software's own task */
static void job(void *arg)
{
    s_alive = NOW();
    if (!s_ping) return;
    s_ping = false;
    if (!s_pcb) { s_pcb = raw_new(IP_PROTO_ICMP); if (!s_pcb) return; raw_recv(s_pcb, pong, NULL); raw_bind(s_pcb, IP_ADDR_ANY); }
    struct pbuf *p = pbuf_alloc(PBUF_IP, sizeof(struct icmp_echo_hdr), PBUF_RAM);
    if (!p) { s_send_err++; return; }
    struct icmp_echo_hdr *e = p->payload;
    memset(e, 0, sizeof(*e));
    ICMPH_TYPE_SET(e, ICMP_ECHO); e->id = ID; e->seqno = ++s_seq;
    e->chksum = inet_chksum(e, sizeof(*e));
    s_sent_at = NOW(); s_sent++;
    if (raw_sendto(s_pcb, p, &s_gw) != ERR_OK) s_send_err++;
    pbuf_free(p);
}

static void got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    const ip_event_got_ip_t *g = data;
    if (id != IP_EVENT_STA_GOT_IP) { s_up = false; return; }
    s_netif = g->esp_netif;
    ip_addr_set_ip4_u32_val(s_gw, g->ip_info.gw.addr);
    s_to_us = s_to_all = s_alive = s_pong = s_music = NOW();
    esp_wifi_internal_reg_rxcb(WIFI_IF_STA, rx);                  /* after every connection: the system sets its own again */
    s_up = true;
}

void netwatch_init(void)
{
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, got_ip, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, got_ip, NULL);
}

static void max_of(uint32_t *m, uint32_t v) { if (v > *m) *m = v; }

/* four times a second */
void netwatch_tick(bool music_expected)
{
    static uint32_t last, turn, report_at, began, sent0, err0, n0, stalls, sent1, got1;
    static uint32_t w_task, w_alive, w_us, w_all, w_pong, w_music;                  /* the longest silence of each link */
    static bool in; static uint8_t good;
    const uint32_t now = NOW(), task = last ? now - last : 0;
    last = now;
    if (!s_up) { in = false; return; }
    const uint32_t alive = now - s_alive, us = now - s_to_us, all = now - s_to_all, pg = now - s_pong, mus = music_expected ? now - s_music : 0;
    if (turn++ % 4 == 0) s_ping = true;
    tcpip_try_callback(job, NULL);

    const bool bad = task > 800 || alive > 800 || pg > 1800 || mus > 1000;
    if (bad && !in) {
        in = true; began = now; sent0 = s_sent; err0 = s_send_err; n0 = s_n_us; stalls++;
        w_task = w_alive = w_us = w_all = w_pong = w_music = 0;
    }
    if (in) {
        max_of(&w_task, task); max_of(&w_alive, alive); max_of(&w_us, us); max_of(&w_all, all); max_of(&w_pong, pg); max_of(&w_music, mus);
        good = bad ? 0 : good + 1;
        if (good >= 4) {
            in = false; good = 0;
            /* read it from the left: the first long silence is the link that stopped */
            ESP_LOGW(TAG, "stall over, %lu ms. Longest silence, ms: radio for us %lu, radio for all %lu, network software %lu, router %lu, music %lu, our tasks %lu. "
                     "Pings sent %lu, not sent %lu, packets in %lu. Signal %d, fast memory %u, largest %u",
                     (unsigned long)(now - began), (unsigned long)w_us, (unsigned long)w_all, (unsigned long)w_alive, (unsigned long)w_pong, (unsigned long)w_music, (unsigned long)w_task,
                     (unsigned long)(s_sent - sent0), (unsigned long)(s_send_err - err0), (unsigned long)(s_n_us - n0), zc_wifi_rssi(),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        }
    }
    if (now - report_at > 600000) {
        if (report_at) ESP_LOGI(TAG, "10 minutes: router answered %lu of %lu, average %lu ms, slowest %lu ms; stalls so far %lu",
                                (unsigned long)(s_got - got1), (unsigned long)(s_sent - sent1), (unsigned long)(s_got != got1 ? s_rtt_sum / (s_got - got1) : 0), (unsigned long)s_rtt_max, (unsigned long)stalls);
        report_at = now; got1 = s_got; sent1 = s_sent; s_rtt_sum = s_rtt_max = 0;
    }
}
