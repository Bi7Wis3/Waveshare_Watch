/*
 * Phone calls over Wi-Fi: one SIP account, UDP, G.711.
 *
 * Two tasks do the work:
 *  - "sip" owns the signalling socket and every SIP state. The public functions only change the settings or
 *    put a command in its queue, so they return at once. It ends when the account is switched off.
 *  - "sip_media" runs the sound of a call: microphone -> network and network -> speaker. The audio clock paces
 *    it (reading 20 ms from the microphone takes 20 ms); its socket never blocks.
 * An lv_timer in the LVGL task lights the screen, opens the phone app and buzzes for an incoming call.
 *
 * Registration: IDLE -> REGISTERING -> OK (refreshed at half time) or WAIT (retry later) -> UNREGISTER.
 * Call:  INVITING -> TALKING             we call; hanging up before the answer goes through CANCELLING
 *        RINGING -> ANSWERED -> TALKING  they call; ANSWERED waits for their ACK
 * The state shown to the apps (s_pub) is separate: it moves to ENDED at once while a goodbye is still on its way.
 */
#include "sip_service.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "sip_proto.h"
#include "watch_core.h"

static const char *TAG = "sip";

/* ---- To tune on the device --------------------------------------------- */

/*
 * Echo. The speaker sits right next to the microphones, so the other side would hear itself loudly. Real echo
 * cancelling needs a microphone signal that does not clip. Instead the microphone is turned down hard while
 * the other side is heard, and for a moment after. The price: only one side can talk at a time. Whoever is
 * at the other end wins, and the first word said right after them may be cut.
 *  - echo comes back:              lower ECHO_FAR_LEVEL or the gains, raise ECHO_HOLD_MS
 *  - our voice drops out too much: raise ECHO_FAR_LEVEL, lower ECHO_HOLD_MS
 */
#define CALL_MIC_GAIN_DB 24.0f  /* 0 to 37.5 */
#define ECHO_FAR_LEVEL 250      /* mean level of 20 ms of their sound that counts as talking, of 32767 */
#define ECHO_HOLD_MS 250        /* keep the microphone down this long after; includes ~90 ms of speaker buffer */
#define ECHO_GAIN 1036          /* microphone while they talk: -30 dB, 32768 = unchanged */
#define ECHO_ATTACK_MS 5        /* time to turn the microphone down ... */
#define ECHO_RELEASE_MS 100     /* ... and up again: slower, so it does not click */

#define JITTER_TARGET_MS 60     /* waiting time of arriving sound: more survives worse Wi-Fi but delays talk */
#define JITTER_MAX_MS 160       /* skip ahead when more than this is waiting */

/* ---- Protocol constants ------------------------------------------------ */

#define SIP_PORT 5060
#define T1_MS 500
#define T2_MS 4000
#define GIVE_UP_MS (64 * T1_MS)
#define EXPIRES_S 300
#define KEEPALIVE_MS 25000
#define RETRY_FIRST_S 5
#define RETRY_MAX_S 60
#define RETRY_REFUSED_S 300     /* after a wrong password: servers ban those who keep trying */
#define RING_IN_MS 45000
#define RING_OUT_MS 120000
#define ENDED_SHOW_MS 4000
#define NET_LOST_MS 8000        /* a call survives Wi-Fi being away for this long */
#define GOODBYE_MS 3000         /* time to unregister before letting go */

#define POLL_MS 50
#define RTP_MAX 1024
#define SDP_MAX 768
#define ALLOW "Allow: INVITE, ACK, CANCEL, BYE, OPTIONS, INFO\r\n"

/* ---- Shared state, guarded by s_lock ----------------------------------- */

typedef struct {
    char server[80], user[64], password[64];
} account_t;

static SemaphoreHandle_t s_lock;
static QueueHandle_t s_queue;
static account_t s_account;
static uint32_t s_account_gen; /* counts changes, so the task notices */
static bool s_enabled;
static bool s_task_running;
static volatile int s_volume;

static struct {
    watch_sip_reg_t reg;
    watch_call_state_t call;
    char reg_reason[48], call_reason[48], peer[48];
    int64_t active_since;
    uint32_t talk_ms;
    bool muted, outgoing;
    uint32_t id; /* counts calls: a tap meant for one call must not hit the next */
} s_pub;

typedef enum { CMD_CALL, CMD_ANSWER, CMD_HANGUP } cmd_type_t;

typedef struct {
    cmd_type_t type;
    uint32_t id;
    char number[64];
} cmd_t;

static void lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void set_reg(watch_sip_reg_t reg, const char *reason)
{
    lock();
    s_pub.reg = reg;
    strlcpy(s_pub.reg_reason, reason, sizeof(s_pub.reg_reason));
    unlock();
    ESP_LOGI(TAG, "registration state %d %s", reg, reason);
}

/* Takes the phone for a new call. False when there already is one. */
static bool claim_call(watch_call_state_t state, const char *peer)
{
    lock();
    const bool ok = s_pub.reg == WATCH_SIP_READY && (s_pub.call == WATCH_CALL_IDLE || s_pub.call == WATCH_CALL_ENDED);
    if (ok) {
        s_pub.call = state;
        s_pub.outgoing = state == WATCH_CALL_DIALING;
        s_pub.muted = false;
        s_pub.talk_ms = 0;
        s_pub.call_reason[0] = 0;
        strlcpy(s_pub.peer, peer, sizeof(s_pub.peer));
        s_pub.id++;
    }
    unlock();
    return ok;
}

static watch_call_state_t call_state(void)
{
    lock();
    const watch_call_state_t state = s_pub.call;
    unlock();
    return state;
}

static void set_call(watch_call_state_t state, const char *reason)
{
    lock();
    if (s_pub.call == WATCH_CALL_ACTIVE && state != WATCH_CALL_ACTIVE) {
        s_pub.talk_ms = now_ms() - s_pub.active_since;
    } else if (state == WATCH_CALL_ACTIVE && s_pub.call != WATCH_CALL_ACTIVE) {
        s_pub.active_since = now_ms();
    }
    s_pub.call = state;
    strlcpy(s_pub.call_reason, reason, sizeof(s_pub.call_reason));
    unlock();
    ESP_LOGI(TAG, "call state %d %s", state, reason);
}

/* ---- Media: the sound of a call ---------------------------------------- */

typedef struct {
    int sock;
    struct sockaddr_in to; /* from their SDP; port 0 = nowhere */
    sip_codec_t codec;
    int pt, dtmf_pt;
    bool send; /* false while they have us on hold */
} media_params_t;

static struct {
    bool run;
    bool taken;       /* the media task has the socket and will close it */
    uint32_t session; /* one per call */
    uint32_t gen;     /* one per change */
    media_params_t p;
} s_media; /* guarded by s_lock */

static TaskHandle_t s_media_task;
static QueueHandle_t s_dtmf;
static volatile uint32_t s_media_failed; /* the session that found no working audio */

static struct {
    uint32_t sent, send_errors;
    int depth_ms;
    uint32_t received, lost, late, concealed, resyncs;
    char codec[8];
} s_stats; /* written by the media task only; a torn read just prints an odd number */

typedef struct {
    int gain;    /* now, 32768 = 1 */
    int hold_ms; /* time left with the microphone down */
} echo_t;

static void echo_far(echo_t *e, const int16_t *pcm, size_t n)
{
    int32_t sum = 0;
    for (size_t i = 0; i < n; i++) {
        sum += pcm[i] < 0 ? -pcm[i] : pcm[i];
    }
    if (sum / (int32_t)n >= ECHO_FAR_LEVEL) {
        e->hold_ms = ECHO_HOLD_MS;
    } else if (e->hold_ms > 0) {
        e->hold_ms -= 20;
    }
}

static void echo_near(echo_t *e, int16_t *pcm, size_t n)
{
    const int down = (32768 - ECHO_GAIN) / (ECHO_ATTACK_MS * 16) + 1;
    const int up = (32768 - ECHO_GAIN) / (ECHO_RELEASE_MS * 16) + 1;
    for (size_t i = 0; i < n; i++) {
        if (e->hold_ms > 0) {
            e->gain = e->gain - down > ECHO_GAIN ? e->gain - down : ECHO_GAIN;
        } else {
            e->gain = e->gain + up < 32768 ? e->gain + up : 32768;
        }
        pcm[i] = (int32_t)(((int64_t)pcm[i] * e->gain) >> 15);
    }
}

/* What the media task works with; about 16 KB, so it lives in PSRAM. */
typedef struct {
    sip_jb_t jb;
    uint8_t packet[RTP_MAX];
    int16_t decoded[RTP_MAX];
    int16_t wide[2 * SIP_FRAME], narrow[SIP_FRAME];
    sip_resampler_t down, up;
    echo_t echo;
    uint16_t seq;
    uint32_t ts, ssrc;
    bool marker;
    /* Where their sound really comes from, which behind a router is not what the SDP says. */
    struct sockaddr_in from;
    int64_t from_seen;
    /* The key press being sent. */
    char digit;
    int digit_step;
    uint32_t digit_ts;
} media_t;

static void media_receive(media_t *m, const media_params_t *p)
{
    for (int i = 0; i < 16; i++) { /* a limit, so a flood cannot stall the sound */
        struct sockaddr_in src;
        socklen_t src_len = sizeof(src);
        const int len = recvfrom(p->sock, m->packet, sizeof(m->packet), MSG_DONTWAIT, (struct sockaddr *)&src, &src_len);
        if (len < 0) {
            break;
        }
        sip_rtp_t h;
        if (!sip_rtp_parse(&h, m->packet, len) || (h.pt != p->pt && h.pt != p->dtmf_pt)) {
            continue;
        }
        /* Stay with one sender; take another only after two seconds of silence from the first. */
        const bool same = src.sin_addr.s_addr == m->from.sin_addr.s_addr && src.sin_port == m->from.sin_port;
        if (!same) {
            if (m->from.sin_port && now_ms() - m->from_seen < 2000) {
                continue;
            }
            m->from = src;
        }
        m->from_seen = now_ms();
        sip_jb_count(&m->jb, h.seq);
        if (h.pt != p->pt) {
            continue; /* a key pressed at the other side */
        }
        for (size_t s = 0; s < h.payload_len; s++) {
            m->decoded[s] = p->codec == SIP_CODEC_PCMA ? sip_alaw_decode(h.payload[s]) : sip_ulaw_decode(h.payload[s]);
        }
        sip_jb_put(&m->jb, h.ssrc, h.ts, m->decoded, h.payload_len);
    }
}

/* A key press (RFC 4733) takes the place of the sound: three packets, then three that say it ended. */
#define DTMF_STEPS 6
#define DTMF_GAP 5 /* frames of sound before the next key */

static bool media_dtmf(media_t *m, const media_params_t *p, sip_rtp_t *h, uint8_t payload[4])
{
    if (!m->digit) {
        if (p->dtmf_pt < 0 || xQueueReceive(s_dtmf, &m->digit, 0) != pdTRUE) {
            return false;
        }
        m->digit_step = 0;
        m->digit_ts = m->ts;
    }
    const int step = m->digit_step++;
    if (step >= DTMF_STEPS) {
        if (step >= DTMF_STEPS + DTMF_GAP) {
            m->digit = 0;
        }
        return false;
    }
    const bool end = step >= DTMF_STEPS / 2;
    const int frames = end ? DTMF_STEPS / 2 + 1 : step + 1;
    sip_dtmf_pack(m->digit, end, frames * SIP_FRAME, payload);
    h->pt = p->dtmf_pt;
    h->marker = step == 0;
    h->ts = m->digit_ts;
    return true;
}

static void media_send(media_t *m, const media_params_t *p)
{
    if (p->send && p->to.sin_port) {
        uint8_t out[SIP_RTP_HEADER + SIP_FRAME];
        uint8_t *payload = out + SIP_RTP_HEADER;
        size_t n = 4;
        sip_rtp_t h = {.pt = p->pt, .marker = m->marker, .seq = m->seq++, .ts = m->ts, .ssrc = m->ssrc};
        if (!media_dtmf(m, p, &h, payload)) {
            n = SIP_FRAME;
            for (int i = 0; i < SIP_FRAME; i++) {
                payload[i] = p->codec == SIP_CODEC_PCMA ? sip_alaw_encode(m->narrow[i]) : sip_ulaw_encode(m->narrow[i]);
            }
            m->marker = false;
        }
        sip_rtp_pack(&h, out);
        const struct sockaddr_in *to = m->from.sin_port ? &m->from : &p->to;
        if (sendto(p->sock, out, SIP_RTP_HEADER + n, MSG_DONTWAIT, (const struct sockaddr *)to, sizeof(*to)) > 0) {
            s_stats.sent++;
        } else {
            s_stats.send_errors++;
        }
    }
    m->ts += SIP_FRAME;
}

static void media_run(media_t *m, media_params_t p, uint32_t session, uint32_t gen)
{
    /* A call goes before a recording or a tune. */
    watch_player_stop();
    watch_recorder_stop();

    memset(m, 0, sizeof(*m));
    sip_jb_init(&m->jb, JITTER_TARGET_MS, JITTER_MAX_MS);
    m->echo.gain = 32768;
    m->seq = esp_random();
    m->ts = esp_random();
    m->ssrc = esp_random();
    m->marker = true;
    memset(&s_stats, 0, sizeof(s_stats));
    xQueueReset(s_dtmf);

    int volume = s_volume;
    int errors = 0;
    if (board_audio_duplex_start() != ESP_OK) {
        s_media_failed = session;
    } else {
        board_audio_duplex_set_mic_gain(CALL_MIC_GAIN_DB);
        board_audio_duplex_set_volume(volume);
    }
    while (s_media_failed != session) {
        lock();
        const bool run = s_media.run && s_media.session == session;
        const bool muted = s_pub.muted;
        if (run && s_media.gen != gen) {
            gen = s_media.gen;
            if (s_media.p.to.sin_addr.s_addr != p.to.sin_addr.s_addr || s_media.p.to.sin_port != p.to.sin_port) {
                memset(&m->from, 0, sizeof(m->from)); /* they moved: learn the address again */
            }
            p = s_media.p;
        }
        unlock();
        if (!run) {
            break;
        }
        if (volume != s_volume) {
            volume = s_volume;
            board_audio_duplex_set_volume(volume);
        }
        strlcpy(s_stats.codec, p.codec == SIP_CODEC_PCMA ? "PCMA" : "PCMU", sizeof(s_stats.codec));

        if (board_audio_duplex_read(m->wide, 2 * SIP_FRAME) != ESP_OK) {
            if (++errors > 25) {
                s_media_failed = session;
            }
            memset(m->wide, 0, sizeof(m->wide));
            vTaskDelay(pdMS_TO_TICKS(20));
        } else {
            errors = 0;
        }
        echo_near(&m->echo, m->wide, 2 * SIP_FRAME);
        if (muted) {
            memset(m->wide, 0, sizeof(m->wide));
        }
        sip_down2(&m->down, m->wide, m->narrow, SIP_FRAME);
        media_send(m, &p);

        media_receive(m, &p);
        sip_jb_get(&m->jb, m->narrow);
        echo_far(&m->echo, m->narrow, SIP_FRAME);
        sip_up2(&m->up, m->narrow, SIP_FRAME, m->wide);
        board_audio_duplex_write(m->wide, 2 * SIP_FRAME);

        s_stats.received = m->jb.received;
        s_stats.lost = m->jb.lost;
        s_stats.late = m->jb.late;
        s_stats.concealed = m->jb.concealed;
        s_stats.resyncs = m->jb.resyncs;
        s_stats.depth_ms = sip_jb_depth_ms(&m->jb);
    }
    board_audio_duplex_stop();
    close(p.sock);
}

static void media_task(void *arg)
{
    media_t *m = arg;
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        while (true) {
            lock();
            const bool start = s_media.run && !s_media.taken;
            const media_params_t p = s_media.p;
            const uint32_t session = s_media.session, gen = s_media.gen;
            if (start) {
                s_media.taken = true;
            }
            unlock();
            if (!start) {
                break;
            }
            media_run(m, p, session, gen);
        }
    }
}

/* Hands the socket and the parameters to the media task. */
static bool media_start(const media_params_t *p)
{
    if (!s_media_task) {
        media_t *m = heap_caps_calloc(1, sizeof(*m), MALLOC_CAP_SPIRAM);
        if (!s_dtmf) {
            s_dtmf = xQueueCreate(16, sizeof(char));
        }
        /* Above the UI, below the network. It stays: the next call needs it again. */
        if (!m || !s_dtmf || xTaskCreate(media_task, "sip_media", 5120, m, 10, &s_media_task) != pdPASS) {
            ESP_LOGE(TAG, "no memory for the sound");
            s_media_task = NULL;
            free(m);
            return false;
        }
    }
    lock();
    s_media.p = *p;
    s_media.session++;
    s_media.gen++;
    s_media.run = true;
    s_media.taken = false;
    unlock();
    xTaskNotifyGive(s_media_task);
    return true;
}

static void media_change(const media_params_t *p)
{
    lock();
    s_media.p = *p;
    s_media.gen++;
    unlock();
}

static void media_stop(void)
{
    lock();
    const bool orphan = s_media.run && !s_media.taken; /* it never got to it */
    const int sock = s_media.p.sock;
    s_media.run = false;
    unlock();
    if (orphan) {
        close(sock);
    }
}

/* ---- The signalling task's own state ----------------------------------- */

typedef enum { TX_REGISTER, TX_INVITE, TX_CANCEL, TX_BYE, TX_COUNT } tx_id_t;

/* A request of ours on its way: repeated until something comes back. */
typedef struct {
    bool active;
    bool provisional; /* a 1xx came */
    char branch[40];
    uint32_t cseq;
    struct sockaddr_in to;
    int64_t next, give_up;
    int interval;
    size_t len;
    char msg[SIP_MAX_MSG];
} tx_t;

typedef enum { REG_IDLE, REG_REGISTERING, REG_OK, REG_WAIT, REG_UNREGISTER } reg_phase_t;
typedef enum { CALL_NONE, CALL_INVITING, CALL_CANCELLING, CALL_RINGING, CALL_ANSWERED, CALL_TALKING } call_phase_t;

typedef struct {
    call_phase_t phase;
    bool cancel_wanted; /* CANCELLING, but it may only be sent after a first response */
    bool bye_wanted;    /* hung up before their ACK: say goodbye after it */
    char call_id[160], local_tag[24], remote_tag[128];
    char local[320], remote[320]; /* the From / To values of our requests */
    char uri[320];                /* INVITE: whom we call */
    char target[256];             /* their Contact: where requests within the call go */
    char route[640];
    uint32_t cseq, invite_cseq, remote_cseq;
    struct sockaddr_in signalling; /* where their messages come from */
    int auth_tries;
    bool bye_auth; /* the BYE was already repeated with a login */
    int64_t deadline; /* ringing too long */
    int rtp_sock;     /* until the media task takes it, else -1 */
    uint16_t rtp_port;
    bool media;       /* running */
    media_params_t media_params;
    uint32_t sdp_session, sdp_version;
    char ack[2048];   /* sent again whenever their 200 is */
    size_t ack_len;
    struct sockaddr_in ack_to;
} call_t;

/* Their INVITE: the request is kept to answer it later, the last answer to repeat it. */
typedef struct {
    bool wait_ack;
    bool offered; /* the INVITE had no SDP, so our 200 has the offer and their ACK the answer */
    struct sockaddr_in from;
    char req_text[SIP_MAX_MSG + 1];
    sip_msg_t req; /* points into req_text */
    char last[SIP_MAX_MSG];
    size_t last_len;
    int64_t next, give_up;
    int interval;
} incoming_t;

typedef struct {
    account_t acct; /* the one in use */
    uint32_t gen;
    char server_host[80];
    char user_esc[128];
    struct sockaddr_in server;

    int sock;
    bool net_up;
    char ip[16];
    uint16_t port;
    char pub_ip[16]; /* how the server sees us */
    uint16_t pub_port;
    int64_t net_check, net_lost, keepalive;

    reg_phase_t reg;
    char reg_call_id[48], reg_tag[24];
    uint32_t reg_cseq;
    int reg_tries, retry_s, expires;
    int contact_fixes;
    char contact[192], old_contact[192]; /* the address book entry at the server, and one to remove */
    int64_t reg_at; /* next refresh or retry */
    int64_t goodbye;

    char last_nonce[256];
    uint32_t nonce_count;
    char instance[9]; /* marks our branches */

    tx_t tx[TX_COUNT];
    call_t call;
    incoming_t in;
    char dial[64]; /* wanted, waiting for a cancelled call to clear */
    int64_t dial_by, ended_until;

    char rx[SIP_MAX_MSG + 1];
    char out[SIP_MAX_MSG];
    char sdp[SDP_MAX];
    char auth[1024];
    sip_msg_t msg;
} sip_t;

static sip_t *c; /* only the sip task touches it; in PSRAM, it is about 45 KB */

/* ---- Small helpers ----------------------------------------------------- */

static void random_hex(char *out, size_t size)
{
    for (size_t i = 0; i + 1 < size; i++) {
        out[i] = "0123456789abcdef"[esp_random() & 15];
    }
    out[size - 1] = 0;
}

static void new_branch(char out[40])
{
    char unique[17];
    random_hex(unique, sizeof(unique));
    snprintf(out, 40, "z9hG4bK%s%s", c->instance, unique);
}

/* Whether a response belongs to something this phone sent since it started. */
static bool our_branch(sip_str_t branch)
{
    char start[17];
    snprintf(start, sizeof(start), "z9hG4bK%s", c->instance);
    return branch.n == 31 && !memcmp(branch.p, start, 15);
}

static bool same_text(sip_str_t s, const char *text)
{
    return sip_str_is(s, text);
}

static void addr_ip(const struct sockaddr_in *a, char out[16])
{
    const uint8_t *b = (const uint8_t *)&a->sin_addr.s_addr;
    snprintf(out, 16, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

static void send_to(const char *data, size_t len, const struct sockaddr_in *to)
{
    if (c->sock >= 0 && to->sin_port) {
        sendto(c->sock, data, len, MSG_DONTWAIT, (const struct sockaddr *)to, sizeof(*to));
    }
}

/* An address sound or messages may be sent to: one machine, not a group, not ourselves. */
static bool usable_ip(const uint8_t ip[4])
{
    return ip[0] != 0 && ip[0] != 127 && ip[0] < 224;
}

static bool private_ip(const uint8_t ip[4])
{
    return ip[0] == 10 || (ip[0] == 172 && (ip[1] & 0xF0) == 16) || (ip[0] == 192 && ip[1] == 168) ||
           (ip[0] == 169 && ip[1] == 254) || (ip[0] == 100 && (ip[1] & 0xC0) == 64);
}

/*
 * Where requests within a call go: the first proxy of the route, else their Contact. A server behind a router
 * may give its private address there, and names would need a slow lookup; then the address their messages
 * come from is the one that works.
 */
static struct sockaddr_in dialog_addr(const call_t *call)
{
    struct sockaddr_in to = call->signalling;
    const uint8_t *seen = (const uint8_t *)&call->signalling.sin_addr.s_addr;
    const char *text = call->route[0] ? call->route + strlen("Route: ") : call->target;
    sip_str_t rest = {text, strcspn(text, "\r\n")}, first;
    sip_addr_t addr;
    uint8_t ip[4];
    if (!sip_list_next(&rest, &first) || !sip_addr_parse(first, &addr) || !sip_parse_ip4(addr.host, ip) ||
        !usable_ip(ip)) {
        return to;
    }
    if (private_ip(ip) && memcmp(ip, seen, 2) != 0) {
        return to;
    }
    memcpy(&to.sin_addr.s_addr, ip, 4);
    to.sin_port = htons(addr.port ? addr.port : SIP_PORT);
    return to;
}

/* ---- Requests ---------------------------------------------------------- */

static void tx_send(tx_id_t id, const sip_buf_t *b, const char *branch, uint32_t cseq, struct sockaddr_in to)
{
    tx_t *tx = &c->tx[id];
    if (b->overflow || b->len > sizeof(tx->msg)) {
        ESP_LOGE(TAG, "request %d is too long", id);
        tx->active = false;
        return;
    }
    memcpy(tx->msg, b->p, b->len);
    tx->len = b->len;
    if (branch != tx->branch) {
        strlcpy(tx->branch, branch, sizeof(tx->branch));
    }
    tx->cseq = cseq;
    tx->to = to;
    tx->active = true;
    tx->provisional = false;
    tx->interval = T1_MS;
    tx->next = now_ms() + T1_MS;
    tx->give_up = now_ms() + GIVE_UP_MS;
    send_to(tx->msg, tx->len, &to);
}

/* Writes the login line for a challenge into c->auth. */
static bool make_auth(const sip_msg_t *resp, const char *method, const char *uri, bool *stale)
{
    sip_challenge_t *ch = heap_caps_malloc(sizeof(*ch), MALLOC_CAP_SPIRAM);
    if (!ch) {
        return false;
    }
    bool ok = sip_challenge_parse(resp, ch);
    if (ok) {
        if (strcmp(ch->nonce, c->last_nonce) != 0) {
            strlcpy(c->last_nonce, ch->nonce, sizeof(c->last_nonce));
            c->nonce_count = 0;
        }
        char cnonce[17];
        random_hex(cnonce, sizeof(cnonce));
        *stale = ch->stale;
        ok = sip_put_auth(c->auth, sizeof(c->auth), ch, c->acct.user, c->acct.password, method, uri, ++c->nonce_count,
                          cnonce);
    }
    free(ch);
    return ok;
}

static void send_register(bool remove, const char *auth)
{
    char uri[100], from[320], to[256], branch[40];
    snprintf(uri, sizeof(uri), "sip:%s", c->acct.server);
    snprintf(to, sizeof(to), "<sip:%s@%s>", c->user_esc, c->server_host);
    snprintf(from, sizeof(from), "%s;tag=%s", to, c->reg_tag);
    if (!remove) {
        snprintf(c->contact, sizeof(c->contact), "<sip:%s@%s:%u>", c->user_esc, c->pub_ip, c->pub_port);
    }
    new_branch(branch);
    const sip_request_t r = {
        .method = "REGISTER", .uri = uri, .ip = c->ip, .port = c->port, .branch = branch, .route = "",
        .from = from, .to = to, .call_id = c->reg_call_id, .cseq = ++c->reg_cseq,
    };
    sip_buf_t b;
    sip_buf_init(&b, c->out, sizeof(c->out));
    sip_put_request(&b, &r);
    sip_put(&b, "Contact: %s;expires=%d\r\n", c->contact, remove ? 0 : c->expires);
    if (c->old_contact[0] && !remove && strcmp(c->old_contact, c->contact)) {
        sip_put(&b, "Contact: %s;expires=0\r\n", c->old_contact);
    }
    sip_put(&b, "Expires: %d\r\n%s" ALLOW, remove ? 0 : c->expires, auth);
    sip_end(&b, NULL);
    tx_send(TX_REGISTER, &b, branch, r.cseq, c->server);
}

static void put_contact(sip_buf_t *b)
{
    sip_put(b, "Contact: <sip:%s@%s:%u>\r\n", c->user_esc, c->pub_ip, c->pub_port);
}

static bool make_sdp(const sip_sdp_t *offer)
{
    call_t *call = &c->call;
    return sip_sdp_build(c->sdp, sizeof(c->sdp), c->pub_ip, call->rtp_port, call->sdp_session, call->sdp_version++, offer);
}

static void send_invite(const char *auth)
{
    call_t *call = &c->call;
    char branch[40];
    new_branch(branch);
    call->invite_cseq = ++call->cseq;
    const sip_request_t r = {
        .method = "INVITE", .uri = call->uri, .ip = c->ip, .port = c->port, .branch = branch, .route = "",
        .from = call->local, .to = call->remote, .call_id = call->call_id, .cseq = call->invite_cseq,
    };
    sip_buf_t b;
    sip_buf_init(&b, c->out, sizeof(c->out));
    sip_put_request(&b, &r);
    put_contact(&b);
    sip_put(&b, "%s" ALLOW, auth);
    make_sdp(NULL);
    sip_end(&b, c->sdp);
    tx_send(TX_INVITE, &b, branch, r.cseq, c->server);
}

static void send_cancel(void)
{
    call_t *call = &c->call;
    tx_t *invite = &c->tx[TX_INVITE];
    const sip_request_t r = {
        .method = "CANCEL", .uri = call->uri, .ip = c->ip, .port = c->port, .branch = invite->branch, .route = "",
        .from = call->local, .to = call->remote, .call_id = call->call_id, .cseq = call->invite_cseq,
    };
    sip_buf_t b;
    sip_buf_init(&b, c->out, sizeof(c->out));
    sip_put_request(&b, &r);
    sip_end(&b, NULL);
    tx_send(TX_CANCEL, &b, invite->branch, r.cseq, invite->to);
    call->cancel_wanted = false;
    invite->give_up = now_ms() + GIVE_UP_MS;
}

/* ACK (for a 200) and BYE: requests within the call. */
static void put_in_dialog(sip_buf_t *b, const char *method, uint32_t cseq, const char *branch, const char *auth)
{
    call_t *call = &c->call;
    const sip_request_t r = {
        .method = method, .uri = call->target, .ip = c->ip, .port = c->port, .branch = branch, .route = call->route,
        .from = call->local, .to = call->remote, .call_id = call->call_id, .cseq = cseq,
    };
    sip_buf_init(b, c->out, sizeof(c->out));
    sip_put_request(b, &r);
    sip_put(b, "%s", auth);
    sip_end(b, NULL);
}

static void send_bye(const char *auth)
{
    char branch[40];
    new_branch(branch);
    sip_buf_t b;
    put_in_dialog(&b, "BYE", ++c->call.cseq, branch, auth);
    tx_send(TX_BYE, &b, branch, c->call.cseq, dialog_addr(&c->call));
}

/* ---- The end of a call ------------------------------------------------- */

static void end_call(call_phase_t phase, const char *reason)
{
    call_t *call = &c->call;
    if (call->media) {
        media_stop();
        call->media = false;
    }
    if (call->rtp_sock >= 0) {
        close(call->rtp_sock);
        call->rtp_sock = -1;
    }
    call->phase = phase;
    set_call(WATCH_CALL_ENDED, reason);
    c->ended_until = now_ms() + ENDED_SHOW_MS;
}

/* ---- Sound of the current call ----------------------------------------- */

static bool open_rtp(void)
{
    call_t *call = &c->call;
    call->rtp_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (call->rtp_sock < 0) {
        return false;
    }
    for (int i = 0; i < 10; i++) {
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_ANY)};
        call->rtp_port = 10000 + (esp_random() % 5000) * 2;
        a.sin_port = htons(call->rtp_port);
        if (bind(call->rtp_sock, (struct sockaddr *)&a, sizeof(a)) == 0) {
            const int tos = 0xB8; /* voice goes first on Wi-Fi */
            setsockopt(call->rtp_sock, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
            return true;
        }
    }
    close(call->rtp_sock);
    call->rtp_sock = -1;
    return false;
}

/* Starts the sound, or changes it, to what their SDP says. */
static bool use_sdp(const sip_sdp_t *sdp, bool is_answer)
{
    call_t *call = &c->call;
    media_params_t *p = &call->media_params;
    p->codec = sip_sdp_choose(sdp, is_answer, &p->pt);
    if (p->codec == SIP_CODEC_NONE) {
        return false;
    }
    p->dtmf_pt = sdp->dtmf_pt;
    p->to = (struct sockaddr_in){.sin_family = AF_INET};
    if (usable_ip(sdp->ip)) {
        memcpy(&p->to.sin_addr.s_addr, sdp->ip, 4);
        p->to.sin_port = htons(sdp->port);
    }
    p->send = p->to.sin_port && (sdp->dir == SIP_SENDRECV || sdp->dir == SIP_RECVONLY);
    if (call->media) {
        media_change(p);
        return true;
    }
    p->sock = call->rtp_sock;
    if (!media_start(p)) {
        return false;
    }
    call->rtp_sock = -1;
    call->media = true;
    return true;
}

static bool parse_sdp(const sip_msg_t *m, sip_sdp_t *out)
{
    return m->body.n && sip_sdp_parse(m->body, out);
}

/* ---- Outgoing calls ---------------------------------------------------- */

static void start_invite(void)
{
    call_t *call = &c->call;
    memset(call, 0, sizeof(*call));
    call->rtp_sock = -1;
    char user[200];
    if (!sip_escape_user(c->dial, user, sizeof(user)) || !open_rtp()) {
        c->dial[0] = 0;
        end_call(CALL_NONE, "Call failed");
        return;
    }
    c->dial[0] = 0;
    char id[25];
    random_hex(id, sizeof(id));
    random_hex(call->local_tag, 17);
    snprintf(call->call_id, sizeof(call->call_id), "%s@%s", id, c->ip);
    snprintf(call->uri, sizeof(call->uri), "sip:%s@%s", user, c->acct.server);
    snprintf(call->local, sizeof(call->local), "<sip:%s@%s>;tag=%s", c->user_esc, c->server_host, call->local_tag);
    snprintf(call->remote, sizeof(call->remote), "<sip:%s@%s>", user, c->server_host);
    call->signalling = c->server;
    call->sdp_session = esp_random();
    call->deadline = now_ms() + RING_OUT_MS;
    call->phase = CALL_INVITING;
    send_invite("");
}

/* Fills in the other side of the call from their 200 or INVITE. */
static bool learn_dialog(const sip_msg_t *m, sip_str_t remote)
{
    call_t *call = &c->call;
    sip_str_t tag, contacts = sip_header(m, "Contact", 0), contact;
    sip_addr_t addr;
    if (!sip_param(remote, "tag", &tag)) {
        tag = (sip_str_t){"", 0}; /* very old phones have none */
    }
    return sip_str_copy(call->remote_tag, sizeof(call->remote_tag), tag) &&
           sip_str_copy(call->remote, sizeof(call->remote), remote) && sip_list_next(&contacts, &contact) &&
           sip_addr_parse(contact, &addr) && sip_str_copy(call->target, sizeof(call->target), addr.uri) &&
           sip_route_set(m, !m->request, call->route, sizeof(call->route));
}

/* The ACK for a refusal repeats the INVITE's own branch; everything needed is in the response. */
static void ack_refusal(const sip_msg_t *m, const char *uri, const struct sockaddr_in *to)
{
    char branch[40], from[320], to_value[320], id[160];
    if (!sip_str_copy(branch, sizeof(branch), m->branch) || !sip_str_copy(from, sizeof(from), m->from) ||
        !sip_str_copy(to_value, sizeof(to_value), m->to) || !sip_str_copy(id, sizeof(id), m->call_id)) {
        return;
    }
    const sip_request_t r = {
        .method = "ACK", .uri = uri, .ip = c->ip, .port = c->port, .branch = branch, .route = "",
        .from = from, .to = to_value, .call_id = id, .cseq = m->cseq,
    };
    sip_buf_t b;
    sip_buf_init(&b, c->out, sizeof(c->out));
    sip_put_request(&b, &r);
    sip_end(&b, NULL);
    if (!b.overflow) {
        send_to(b.p, b.len, to);
    }
}

static void send_ack(void)
{
    call_t *call = &c->call;
    char branch[40];
    new_branch(branch);
    sip_buf_t b;
    put_in_dialog(&b, "ACK", call->invite_cseq, branch, "");
    if (b.overflow || b.len > sizeof(call->ack)) {
        ESP_LOGE(TAG, "ACK is too long");
        return;
    }
    memcpy(call->ack, b.p, b.len);
    call->ack_len = b.len;
    call->ack_to = dialog_addr(call);
    send_to(call->ack, call->ack_len, &call->ack_to);
}

static void refusal_reason(int code, char *out, size_t size)
{
    switch (code) {
    case 486: case 600: strlcpy(out, "Busy", size); break;
    case 603: strlcpy(out, "Declined", size); break;
    case 404: case 604: strlcpy(out, "Unknown number", size); break;
    case 480: case 408: strlcpy(out, "No answer", size); break;
    default: snprintf(out, size, "Call failed (%d)", code); break;
    }
}

/* A final answer to an INVITE this phone no longer thinks about: confirm it, and hang up if it was a yes. */
static void on_stray_answer(const sip_msg_t *m, const struct sockaddr_in *src)
{
    if (m->status < 200) {
        return;
    }
    call_t *call = &c->call;
    sip_str_t tag = {"", 0};
    sip_param(m->to, "tag", &tag);
    if (m->status < 300 && same_text(m->call_id, call->call_id) && same_text(tag, call->remote_tag) && call->ack_len) {
        send_to(call->ack, call->ack_len, &call->ack_to); /* our ACK was lost */
        return;
    }
    sip_addr_t addr;
    char uri[256];
    sip_str_t contacts = sip_header(m, "Contact", 0), contact;
    if (!(m->status < 300 && sip_list_next(&contacts, &contact) && sip_addr_parse(contact, &addr)) &&
        !sip_addr_parse(m->to, &addr)) {
        return;
    }
    if (!sip_str_copy(uri, sizeof(uri), addr.uri)) {
        return;
    }
    if (m->status >= 300) {
        ack_refusal(m, uri, src);
        return;
    }
    char branch[40], from[320], to[320], id[160], route[640];
    if (!sip_str_copy(from, sizeof(from), m->from) || !sip_str_copy(to, sizeof(to), m->to) ||
        !sip_str_copy(id, sizeof(id), m->call_id) || !sip_route_set(m, true, route, sizeof(route))) {
        return;
    }
    for (int i = 0; i < 2; i++) {
        new_branch(branch);
        const sip_request_t r = {
            .method = i ? "BYE" : "ACK", .uri = uri, .ip = c->ip, .port = c->port, .branch = branch, .route = route,
            .from = from, .to = to, .call_id = id, .cseq = m->cseq + i,
        };
        sip_buf_t b;
        sip_buf_init(&b, c->out, sizeof(c->out));
        sip_put_request(&b, &r);
        sip_end(&b, NULL);
        if (!b.overflow) {
            send_to(b.p, b.len, src);
        }
    }
}

static void on_invite_response(const sip_msg_t *m, const struct sockaddr_in *src)
{
    call_t *call = &c->call;
    tx_t *tx = &c->tx[TX_INVITE];
    if (!tx->active || !same_text(m->branch, tx->branch) || m->cseq != tx->cseq ||
        !same_text(m->call_id, call->call_id) || (call->phase != CALL_INVITING && call->phase != CALL_CANCELLING)) {
        on_stray_answer(m, src);
        return;
    }
    if (m->status < 200) {
        if (!tx->provisional) {
            tx->provisional = true; /* they have it: stop repeating */
            tx->give_up = INT64_MAX;
        }
        if (call->phase == CALL_CANCELLING) {
            if (call->cancel_wanted) {
                send_cancel();
            }
        } else if ((m->status == 180 || m->status == 183) && call_state() == WATCH_CALL_DIALING) {
            set_call(WATCH_CALL_RINGING, "");
        }
        return;
    }
    tx->active = false;
    if (m->status >= 300) {
        ack_refusal(m, call->uri, &tx->to);
        if (call->phase == CALL_CANCELLING) {
            call->phase = CALL_NONE;
            return;
        }
        if (m->status == 401 || m->status == 407) {
            bool stale = false;
            const bool ok = make_auth(m, "INVITE", call->uri, &stale);
            if (ok && (call->auth_tries == 0 || (stale && call->auth_tries < 3))) {
                call->auth_tries++;
                send_invite(c->auth);
            } else {
                end_call(CALL_NONE, ok ? "Wrong password" : "Login type not supported");
            }
            return;
        }
        char reason[48];
        refusal_reason(m->status, reason, sizeof(reason));
        end_call(CALL_NONE, reason);
        return;
    }

    /* Answered. */
    const bool cancelled = call->phase == CALL_CANCELLING;
    if (!learn_dialog(m, m->to)) {
        on_stray_answer(m, src);
        if (cancelled) {
            call->phase = CALL_NONE;
        } else {
            end_call(CALL_NONE, "Call failed");
        }
        return;
    }
    send_ack();
    if (cancelled) { /* they picked up just as we hung up */
        call->phase = CALL_NONE;
        send_bye("");
        return;
    }
    sip_sdp_t sdp;
    if (!parse_sdp(m, &sdp) || !use_sdp(&sdp, true)) {
        send_bye("");
        end_call(CALL_NONE, "No common sound format");
        return;
    }
    call->phase = CALL_TALKING;
    set_call(WATCH_CALL_ACTIVE, "");
}

/* ---- Registration ------------------------------------------------------ */

static void reg_failed(const char *reason, int retry_s)
{
    c->tx[TX_REGISTER].active = false;
    c->reg = REG_WAIT;
    c->reg_at = now_ms() + retry_s * 1000;
    c->expires = EXPIRES_S;
    set_reg(WATCH_SIP_FAILED, reason);
}

/* Longer pauses each time the server cannot be reached. */
static void reg_unreachable(const char *reason)
{
    reg_failed(reason, c->retry_s);
    c->retry_s = c->retry_s * 2 > RETRY_MAX_S ? RETRY_MAX_S : c->retry_s * 2;
}

static bool resolve_server(void)
{
    char host[80], port[8] = "5060";
    strlcpy(host, c->acct.server, sizeof(host));
    char *colon = strchr(host, ':');
    if (colon) {
        *colon = 0;
        strlcpy(port, colon + 1, sizeof(port));
    }
    const struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM};
    struct addrinfo *found = NULL;
    if (getaddrinfo(host, port, &hints, &found) != 0 || !found) {
        return false;
    }
    memcpy(&c->server, found->ai_addr, sizeof(c->server));
    freeaddrinfo(found);
    return c->server.sin_port != 0;
}

static void start_register(void)
{
    if (c->reg != REG_OK) {
        if (c->reg == REG_IDLE) {
            set_reg(WATCH_SIP_REGISTERING, "");
        }
        /* The lookup can take seconds, so never during a call. */
        if ((c->call.phase == CALL_NONE || !c->server.sin_port) && !resolve_server()) {
            reg_unreachable("Server not found");
            return;
        }
        c->reg = REG_REGISTERING;
    }
    c->reg_tries = 0;
    c->contact_fixes = 0;
    send_register(false, "");
}

/* The server's answer shows which address our messages come from. */
static void learn_public(const sip_msg_t *m)
{
    sip_str_t received, rport;
    uint8_t ip[4];
    uint32_t port;
    if (sip_param(m->via, "received", &received) && sip_parse_ip4(received, ip) && usable_ip(ip)) {
        snprintf(c->pub_ip, sizeof(c->pub_ip), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    }
    if (sip_param(m->via, "rport", &rport) && sip_str_uint(rport, &port) && port > 0 && port < 65536) {
        c->pub_port = port;
    }
}

/* How long the server keeps us: the expires of our own Contact, else the Expires header. */
static int granted_expiry(const sip_msg_t *m)
{
    uint32_t v = c->expires;
    sip_str_t value;
    sip_str_uint(sip_header(m, "Expires", 0), &v);
    for (int i = 0; (value = sip_header(m, "Contact", i)).p; i++) {
        sip_str_t item, expires;
        while (sip_list_next(&value, &item)) {
            sip_addr_t addr;
            uint8_t ip[4], ours[4];
            if (sip_addr_parse(item, &addr) && addr.port == c->pub_port && sip_parse_ip4(addr.host, ip) &&
                sip_parse_ip4((sip_str_t){c->pub_ip, strlen(c->pub_ip)}, ours) && !memcmp(ip, ours, 4) &&
                sip_param(item, "expires", &expires)) {
                sip_str_uint(expires, &v);
            }
        }
    }
    return v < 30 ? 30 : v > 3600 ? 3600 : (int)v;
}

static void on_register_response(const sip_msg_t *m)
{
    tx_t *tx = &c->tx[TX_REGISTER];
    if (!tx->active || !same_text(m->branch, tx->branch) || m->cseq != tx->cseq) {
        return;
    }
    if (m->status < 200) {
        tx->provisional = true;
        return;
    }
    tx->active = false;
    const bool leaving = c->reg == REG_UNREGISTER;
    learn_public(m);

    if (m->status == 401 || m->status == 407) {
        char uri[100];
        snprintf(uri, sizeof(uri), "sip:%s", c->acct.server);
        bool stale = false;
        const bool ok = make_auth(m, "REGISTER", uri, &stale);
        if (ok && (c->reg_tries == 0 || (stale && c->reg_tries < 3))) {
            c->reg_tries++;
            send_register(leaving, c->auth);
        } else if (leaving) {
            c->reg = REG_IDLE;
        } else {
            reg_failed(ok ? "Wrong password" : "Login type not supported", RETRY_REFUSED_S);
        }
        return;
    }
    if (leaving) {
        c->reg = REG_IDLE;
        return;
    }
    if (m->status < 300) {
        char contact[192];
        snprintf(contact, sizeof(contact), "<sip:%s@%s:%u>", c->user_esc, c->pub_ip, c->pub_port);
        if (strcmp(contact, c->contact) && c->contact_fixes++ < 2) {
            /* The server knows us by an address that does not work from outside: replace it. */
            strlcpy(c->old_contact, c->contact, sizeof(c->old_contact));
            c->reg_tries = 0;
            send_register(false, "");
            return;
        }
        c->old_contact[0] = 0;
        c->retry_s = RETRY_FIRST_S;
        c->reg_at = now_ms() + granted_expiry(m) * 500;
        if (c->reg != REG_OK) {
            c->reg = REG_OK;
            c->keepalive = now_ms() + KEEPALIVE_MS;
            set_reg(WATCH_SIP_READY, "");
        }
        return;
    }
    uint32_t least;
    if (m->status == 423 && sip_str_uint(sip_header(m, "Min-Expires", 0), &least) && least > (uint32_t)c->expires &&
        least <= 86400) {
        c->expires = least;
        send_register(false, "");
    } else if (m->status == 403) {
        reg_failed("Wrong password", RETRY_REFUSED_S);
    } else if (m->status == 404) {
        reg_failed("Unknown user", RETRY_REFUSED_S);
    } else {
        char reason[48];
        snprintf(reason, sizeof(reason), "Server refused (%d)", m->status);
        reg_unreachable(reason);
    }
}

/* ---- Their requests ---------------------------------------------------- */

/* Where a response goes: back to the sender (RFC 3581), or to the port in their Via if they did not ask. */
static struct sockaddr_in reply_addr(const sip_msg_t *m, const struct sockaddr_in *src)
{
    struct sockaddr_in to = *src;
    sip_str_t unused;
    if (!sip_param(m->via, "rport", &unused)) {
        /* "SIP/2.0/UDP host:port;..." */
        size_t end = 0;
        while (end < m->via.n && m->via.p[end] != ';') {
            end++;
        }
        while (end > 0 && m->via.p[end - 1] == ' ') {
            end--;
        }
        size_t start = end;
        while (start > 0 && m->via.p[start - 1] >= '0' && m->via.p[start - 1] <= '9') {
            start--;
        }
        uint32_t port = SIP_PORT;
        if (start > 0 && m->via.p[start - 1] == ':') {
            sip_str_uint((sip_str_t){m->via.p + start, end - start}, &port);
        }
        to.sin_port = htons(port > 0 && port < 65536 ? port : SIP_PORT);
    }
    return to;
}

static void begin_reply(sip_buf_t *b, const sip_msg_t *m, const struct sockaddr_in *src, int code, const char *reason,
                        const char *tag)
{
    char ip[16];
    addr_ip(src, ip);
    sip_buf_init(b, c->out, sizeof(c->out));
    sip_put_response(b, m, code, reason, tag, ip, ntohs(src->sin_port));
}

/* A short answer that needs no memory of it. */
static void reply(const sip_msg_t *m, const struct sockaddr_in *src, int code, const char *reason)
{
    /* The tag must be the same when the request is repeated, so make it from the request. */
    uint8_t sum[16];
    char tag[17];
    sip_md5(m->via.p, m->via.n, sum);
    for (int i = 0; i < 8; i++) {
        snprintf(tag + 2 * i, 3, "%02x", sum[i]);
    }
    const bool in_call = same_text(m->call_id, c->call.call_id) && c->call.local_tag[0];
    sip_buf_t b;
    begin_reply(&b, m, src, code, reason, in_call ? c->call.local_tag : tag);
    sip_put(&b, ALLOW "Accept: application/sdp\r\n");
    if (code == 420) {
        const sip_str_t require = sip_header(m, "Require", 0);
        sip_put(&b, "Unsupported: %.*s\r\n", (int)require.n, require.p);
    }
    sip_end(&b, NULL);
    if (!b.overflow) {
        const struct sockaddr_in to = reply_addr(m, src);
        send_to(b.p, b.len, &to);
    }
}

/* Answers the INVITE that c->in holds. Final answers are repeated until their ACK comes. */
static void answer_invite(int code, const char *reason, const char *sdp)
{
    incoming_t *in = &c->in;
    sip_buf_t b;
    begin_reply(&b, &in->req, &in->from, code, reason, code == 100 ? NULL : c->call.local_tag);
    if (code > 100 && code < 300) {
        sip_str_t route;
        for (int i = 0; (route = sip_header(&in->req, "Record-Route", i)).p; i++) {
            sip_put(&b, "Record-Route: %.*s\r\n", (int)route.n, route.p);
        }
        put_contact(&b);
        sip_put(&b, ALLOW);
    }
    sip_end(&b, sdp);
    if (b.overflow) {
        ESP_LOGE(TAG, "answer %d is too long", code);
        return;
    }
    memcpy(in->last, b.p, b.len);
    in->last_len = b.len;
    in->wait_ack = code >= 200;
    in->interval = T1_MS;
    in->next = now_ms() + T1_MS;
    in->give_up = now_ms() + GIVE_UP_MS;
    const struct sockaddr_in to = reply_addr(&in->req, &in->from);
    send_to(in->last, in->last_len, &to);
}

/* Keeps their INVITE for the answers to come. The text was parsed once already, so this cannot fail. */
static void keep_invite(const sip_msg_t *m, const char *text, size_t len, const struct sockaddr_in *src)
{
    incoming_t *in = &c->in;
    memcpy(in->req_text, text, len);
    in->req_text[len] = 0;
    sip_parse(&in->req, in->req_text, len);
    in->from = *src;
    in->wait_ack = false;
    c->call.remote_cseq = m->cseq;
}

static bool in_dialog(const sip_msg_t *m)
{
    sip_str_t to_tag = {"", 0}, from_tag = {"", 0};
    sip_param(m->to, "tag", &to_tag);
    sip_param(m->from, "tag", &from_tag);
    return c->call.call_id[0] && same_text(m->call_id, c->call.call_id) && same_text(to_tag, c->call.local_tag) &&
           same_text(from_tag, c->call.remote_tag);
}

/* 200 with SDP, for a new call and for changes during one. */
static void accept_invite(const sip_sdp_t *offer)
{
    c->in.offered = offer == NULL;
    if (!make_sdp(offer)) {
        answer_invite(488, "Not Acceptable Here", NULL);
        return;
    }
    answer_invite(200, "OK", c->sdp);
}

static void on_reinvite(const sip_msg_t *m, const char *text, size_t len, const struct sockaddr_in *src)
{
    call_t *call = &c->call;
    if (call->phase != CALL_TALKING) {
        reply(m, src, call->phase == CALL_NONE ? 481 : 491,
              call->phase == CALL_NONE ? "Call Does Not Exist" : "Request Pending");
        return;
    }
    if (m->cseq < call->remote_cseq) {
        reply(m, src, 500, "Out Of Order");
        return;
    }
    sip_sdp_t sdp;
    const bool has_offer = m->body.n > 0;
    if (has_offer && (!parse_sdp(m, &sdp) || sip_sdp_choose(&sdp, false, NULL) == SIP_CODEC_NONE)) {
        keep_invite(m, text, len, src);
        answer_invite(488, "Not Acceptable Here", NULL);
        return;
    }
    sip_str_t contacts = sip_header(m, "Contact", 0), contact;
    sip_addr_t addr;
    if (sip_list_next(&contacts, &contact) && sip_addr_parse(contact, &addr) && addr.uri.n < sizeof(call->target)) {
        sip_str_copy(call->target, sizeof(call->target), addr.uri);
    }
    keep_invite(m, text, len, src);
    accept_invite(has_offer ? &sdp : NULL);
    if (has_offer) {
        use_sdp(&sdp, false);
    }
}

static void on_invite(const sip_msg_t *m, const char *text, size_t len, const struct sockaddr_in *src)
{
    incoming_t *in = &c->in;
    call_t *call = &c->call;
    if (in->last_len && in->req.call_id.p && m->cseq == in->req.cseq && m->call_id.n == in->req.call_id.n &&
        !memcmp(m->call_id.p, in->req.call_id.p, m->call_id.n) && m->branch.n == in->req.branch.n &&
        !memcmp(m->branch.p, in->req.branch.p, m->branch.n)) {
        const struct sockaddr_in to = reply_addr(m, src);
        send_to(in->last, in->last_len, &to); /* a repeat: our answer was lost */
        return;
    }
    if (sip_header(m, "Require", 0).p) {
        reply(m, src, 420, "Bad Extension");
        return;
    }
    sip_str_t tag;
    if (sip_param(m->to, "tag", &tag)) {
        if (in_dialog(m)) {
            on_reinvite(m, text, len, src);
        } else {
            reply(m, src, 481, "Call Does Not Exist");
        }
        return;
    }
    /* Port scanners ring any phone they find; only calls to our own name are real. */
    sip_addr_t to_uri, from;
    char number[64];
    if (!sip_addr_parse(m->uri, &to_uri) || !sip_addr_parse(m->from, &from)) {
        reply(m, src, 400, "Bad Request");
        return;
    }
    sip_addr_number(&to_uri, number, sizeof(number));
    if (strcasecmp(number, c->acct.user) != 0) {
        reply(m, src, 404, "Not Found");
        return;
    }
    if (c->reg != REG_OK) {
        reply(m, src, 480, "Temporarily Unavailable");
        return;
    }
    sip_sdp_t sdp;
    if (m->body.n && (!parse_sdp(m, &sdp) || sip_sdp_choose(&sdp, false, NULL) == SIP_CODEC_NONE)) {
        reply(m, src, 488, "Not Acceptable Here");
        return;
    }
    sip_addr_number(&from, number, sizeof(number));
    /* A last call whose goodbye is still to be sent also counts as busy. */
    if (c->dial[0] || call->phase != CALL_NONE || !claim_call(WATCH_CALL_INCOMING, number)) {
        reply(m, src, 486, "Busy Here");
        return;
    }

    memset(call, 0, sizeof(*call));
    call->rtp_sock = -1;
    random_hex(call->local_tag, 17);
    call->signalling = *src;
    call->sdp_session = esp_random();
    call->cseq = esp_random() % 10000;
    char to_value[256];
    if (!sip_str_copy(call->call_id, sizeof(call->call_id), m->call_id) || !learn_dialog(m, m->from) ||
        !sip_str_copy(to_value, sizeof(to_value), m->to) || !open_rtp()) {
        reply(m, src, 500, "Server Internal Error");
        end_call(CALL_NONE, "Missed call");
        return;
    }
    snprintf(call->local, sizeof(call->local), "%s;tag=%s", to_value, call->local_tag);
    keep_invite(m, text, len, src);
    call->phase = CALL_RINGING;
    call->deadline = now_ms() + RING_IN_MS;
    ESP_LOGI(TAG, "incoming call");
    answer_invite(100, "Trying", NULL);
    answer_invite(180, "Ringing", NULL);
}

static void on_ack(const sip_msg_t *m)
{
    call_t *call = &c->call;
    if (!c->in.wait_ack || !same_text(m->call_id, call->call_id) || m->cseq != c->in.req.cseq) {
        return;
    }
    c->in.wait_ack = false;
    if (call->phase != CALL_ANSWERED && call->phase != CALL_TALKING) {
        return;
    }
    call->phase = CALL_TALKING;
    if (call->bye_wanted) {
        call->phase = CALL_NONE;
        send_bye("");
        return;
    }
    if (c->in.offered) {
        c->in.offered = false;
        sip_sdp_t sdp;
        if (!parse_sdp(m, &sdp) || !use_sdp(&sdp, true)) {
            send_bye("");
            end_call(CALL_NONE, "No common sound format");
        }
    }
}

static void on_cancel(const sip_msg_t *m, const struct sockaddr_in *src)
{
    const sip_msg_t *inv = &c->in.req;
    if (!inv->call_id.p || !same_text(m->call_id, c->call.call_id) || m->cseq != inv->cseq ||
        m->branch.n != inv->branch.n || memcmp(m->branch.p, inv->branch.p, m->branch.n)) {
        reply(m, src, 481, "Call Does Not Exist");
        return;
    }
    reply(m, src, 200, "OK");
    if (c->call.phase == CALL_RINGING) {
        answer_invite(487, "Request Terminated", NULL);
        end_call(CALL_NONE, "Missed call");
    }
}

static void on_bye(const sip_msg_t *m, const struct sockaddr_in *src)
{
    if (!in_dialog(m)) {
        reply(m, src, 481, "Call Does Not Exist");
        return;
    }
    reply(m, src, 200, "OK");
    if (c->call.phase == CALL_RINGING) {
        answer_invite(487, "Request Terminated", NULL);
        end_call(CALL_NONE, "Missed call");
    } else if (c->call.phase == CALL_ANSWERED || c->call.phase == CALL_TALKING) {
        c->in.wait_ack = false;
        if (c->call.bye_wanted) {
            c->call.phase = CALL_NONE; /* already shown as ended */
        } else {
            end_call(CALL_NONE, "Call ended");
        }
    }
}

static void on_datagram(size_t len, const struct sockaddr_in *src)
{
    sip_msg_t *m = &c->msg;
    if (len > SIP_MAX_MSG || !sip_parse(m, c->rx, len)) {
        return; /* also the empty lines that keep the connection open */
    }
    if (!m->request) {
        if (!our_branch(m->branch)) {
            return;
        }
        tx_t *cancel = &c->tx[TX_CANCEL], *bye = &c->tx[TX_BYE];
        if (sip_str_is(m->cseq_method, "REGISTER")) {
            on_register_response(m);
        } else if (sip_str_is(m->cseq_method, "INVITE")) {
            on_invite_response(m, src);
        } else if (sip_str_is(m->cseq_method, "CANCEL") && same_text(m->branch, cancel->branch)) {
            cancel->active = cancel->active && m->status < 200;
        } else if (sip_str_is(m->cseq_method, "BYE") && bye->active && same_text(m->branch, bye->branch) &&
                   m->status >= 200) {
            bye->active = false;
            bool stale;
            if ((m->status == 401 || m->status == 407) && same_text(m->call_id, c->call.call_id) &&
                !c->call.bye_auth && make_auth(m, "BYE", c->call.target, &stale)) {
                c->call.bye_auth = true;
                send_bye(c->auth);
            }
        }
        return;
    }
    if (sip_str_is(m->method, "INVITE")) {
        on_invite(m, c->rx, len, src);
    } else if (sip_str_is(m->method, "ACK")) {
        on_ack(m);
    } else if (sip_str_is(m->method, "CANCEL")) {
        on_cancel(m, src);
    } else if (sip_str_is(m->method, "BYE")) {
        on_bye(m, src);
    } else if (sip_str_is(m->method, "OPTIONS")) {
        reply(m, src, 200, "OK");
    } else if (sip_str_is(m->method, "INFO") && in_dialog(m)) {
        reply(m, src, 200, "OK");
    } else {
        reply(m, src, 405, "Method Not Allowed");
    }
}

/* ---- The user's wishes ------------------------------------------------- */

static void answer(void)
{
    call_t *call = &c->call;
    if (call->phase != CALL_RINGING) {
        return;
    }
    sip_sdp_t sdp;
    const bool has_offer = parse_sdp(&c->in.req, &sdp);
    accept_invite(has_offer ? &sdp : NULL);
    if (has_offer && !use_sdp(&sdp, false)) {
        call->bye_wanted = true;
        end_call(CALL_ANSWERED, "Call failed");
        return;
    }
    call->phase = CALL_ANSWERED;
    set_call(WATCH_CALL_ACTIVE, "");
}

static void hangup(const char *reason)
{
    call_t *call = &c->call;
    if (c->dial[0]) {
        c->dial[0] = 0;
        set_call(WATCH_CALL_ENDED, "Cancelled");
        c->ended_until = now_ms() + ENDED_SHOW_MS;
        return;
    }
    switch (call->phase) {
    case CALL_INVITING:
        if (c->tx[TX_INVITE].provisional) {
            send_cancel();
        } else {
            call->cancel_wanted = true;
        }
        end_call(CALL_CANCELLING, reason ? reason : "Cancelled");
        break;
    case CALL_RINGING:
        answer_invite(486, "Busy Here", NULL);
        end_call(CALL_NONE, reason ? reason : "Declined");
        break;
    case CALL_ANSWERED:
        if (!call->bye_wanted) {
            call->bye_wanted = true;
            end_call(CALL_ANSWERED, reason ? reason : "Call ended");
        }
        break;
    case CALL_TALKING:
        send_bye("");
        end_call(CALL_NONE, reason ? reason : "Call ended");
        break;
    default:
        break;
    }
}

static void on_command(const cmd_t *cmd)
{
    lock();
    const bool current = cmd->id == s_pub.id;
    unlock();
    if (!current) {
        return;
    }
    switch (cmd->type) {
    case CMD_CALL:
        strlcpy(c->dial, cmd->number, sizeof(c->dial));
        c->dial_by = now_ms() + 2000;
        break;
    case CMD_ANSWER:
        answer();
        break;
    case CMD_HANGUP:
        hangup(NULL);
        break;
    }
}

/* ---- Time passing ------------------------------------------------------ */

static void tx_timed_out(tx_id_t id)
{
    c->tx[id].active = false;
    if (id == TX_REGISTER) {
        if (c->reg == REG_UNREGISTER) {
            c->reg = REG_IDLE;
        } else {
            reg_unreachable("No answer from server");
        }
    } else if (id == TX_INVITE) {
        if (c->call.phase == CALL_INVITING) {
            end_call(CALL_NONE, "No answer from server");
        } else if (c->call.phase == CALL_CANCELLING) {
            c->call.phase = CALL_NONE;
        }
    }
}

static void run_timers(void)
{
    const int64_t now = now_ms();
    for (int i = 0; i < TX_COUNT; i++) {
        tx_t *tx = &c->tx[i];
        if (!tx->active) {
            continue;
        }
        if (now >= tx->give_up) {
            tx_timed_out(i);
        } else if (now >= tx->next && !(i == TX_INVITE && tx->provisional)) {
            send_to(tx->msg, tx->len, &tx->to);
            tx->interval *= 2;
            if (i != TX_INVITE && (tx->interval > T2_MS || tx->provisional)) {
                tx->interval = T2_MS;
            }
            tx->next = now + tx->interval;
        }
    }

    incoming_t *in = &c->in;
    if (in->wait_ack) {
        if (now >= in->give_up) {
            in->wait_ack = false;
            if (c->call.phase == CALL_ANSWERED || c->call.phase == CALL_TALKING) {
                const bool shown = c->call.bye_wanted;
                send_bye("");
                if (shown) {
                    c->call.phase = CALL_NONE;
                } else {
                    end_call(CALL_NONE, "Connection lost");
                }
            }
        } else if (now >= in->next) {
            const struct sockaddr_in to = reply_addr(&in->req, &in->from);
            send_to(in->last, in->last_len, &to);
            in->interval = in->interval * 2 > T2_MS ? T2_MS : in->interval * 2;
            in->next = now + in->interval;
        }
    }

    if (c->call.phase == CALL_RINGING && now >= c->call.deadline) {
        answer_invite(480, "Temporarily Unavailable", NULL);
        end_call(CALL_NONE, "Missed call");
    } else if (c->call.phase == CALL_INVITING && now >= c->call.deadline) {
        hangup("No answer");
    }
    if (c->call.media && s_media_failed && s_media_failed == s_media.session) {
        hangup("Microphone or speaker failed");
    }
    /* Let the last call wind up first, but not for long. */
    if (c->dial[0] && ((!c->tx[TX_INVITE].active && c->call.phase == CALL_NONE) || now >= c->dial_by)) {
        c->tx[TX_INVITE].active = false;
        start_invite();
    }
    if (call_state() == WATCH_CALL_ENDED && now >= c->ended_until) {
        /* A new call may have been asked for just now: only an ended one goes back to idle. */
        lock();
        if (s_pub.call == WATCH_CALL_ENDED) {
            s_pub.call = WATCH_CALL_IDLE;
        }
        unlock();
    }
    if (c->reg == REG_OK && now >= c->keepalive) {
        send_to("\r\n\r\n", 4, &c->server);
        c->keepalive = now + KEEPALIVE_MS;
    }
}

/* ---- Network ----------------------------------------------------------- */

static bool open_socket(void)
{
    c->sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (c->sock < 0) {
        ESP_LOGE(TAG, "no socket");
        return false;
    }
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(SIP_PORT), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(c->sock, (struct sockaddr *)&a, sizeof(a)) != 0) {
        a.sin_port = 0; /* taken: any free one */
        if (bind(c->sock, (struct sockaddr *)&a, sizeof(a)) != 0) {
            close(c->sock);
            c->sock = -1;
            return false;
        }
    }
    socklen_t len = sizeof(a);
    getsockname(c->sock, (struct sockaddr *)&a, &len);
    c->port = ntohs(a.sin_port);
    const struct timeval wait = {.tv_usec = POLL_MS * 1000};
    setsockopt(c->sock, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    return true;
}

static void close_socket(void)
{
    if (c->sock >= 0) {
        close(c->sock);
        c->sock = -1;
    }
    c->ip[0] = 0;
}

static void drop_transactions(void)
{
    for (int i = 0; i < TX_COUNT; i++) {
        c->tx[i].active = false;
    }
    c->in.wait_ack = false;
}

/* The network is gone for good, or has given us another address: nothing in progress can continue. */
static void drop_call(void)
{
    if (c->dial[0] || (c->call.phase != CALL_NONE && call_state() != WATCH_CALL_ENDED)) {
        c->dial[0] = 0;
        end_call(CALL_NONE, "Connection lost");
    }
    c->call.phase = CALL_NONE;
}

static void check_network(void)
{
    const int64_t now = now_ms();
    if (now < c->net_check) {
        return;
    }
    c->net_check = now + 1000;
    watch_wifi_status_t wifi;
    watch_wifi_get_status(&wifi);
    if (wifi.state == WATCH_WIFI_CONNECTED && wifi.ip[0]) {
        if (c->sock < 0 || strcmp(wifi.ip, c->ip)) {
            drop_call();
            drop_transactions();
            close_socket();
            if (!open_socket()) {
                return;
            }
            strlcpy(c->ip, wifi.ip, sizeof(c->ip));
            strlcpy(c->pub_ip, wifi.ip, sizeof(c->pub_ip));
            c->pub_port = c->port;
            c->net_up = false;
        }
        if (!c->net_up) {
            c->net_up = true;
            c->reg = REG_IDLE;
            c->retry_s = RETRY_FIRST_S;
        }
        return;
    }
    if (c->net_up) {
        c->net_up = false;
        c->net_lost = now;
        c->reg = REG_IDLE;
        c->tx[TX_REGISTER].active = false;
    } else if (now - c->net_lost > NET_LOST_MS) {
        drop_call();
        drop_transactions();
    }
    lock();
    const watch_sip_reg_t shown = s_pub.reg;
    unlock();
    if (shown != WATCH_SIP_NO_NETWORK && c->acct.server[0]) {
        set_reg(WATCH_SIP_NO_NETWORK, "");
    }
}

/* ---- The task ---------------------------------------------------------- */

static void load_account(uint32_t gen)
{
    lock();
    c->acct = s_account;
    unlock();
    c->gen = gen;
    strlcpy(c->server_host, c->acct.server, sizeof(c->server_host));
    c->server_host[strcspn(c->server_host, ":")] = 0;
    memset(&c->server, 0, sizeof(c->server));
    if (!sip_escape_user(c->acct.user, c->user_esc, sizeof(c->user_esc))) {
        c->acct.server[0] = 0; /* no user, or one that is far too long */
    }
    c->retry_s = RETRY_FIRST_S;
    c->expires = EXPIRES_S;
    c->old_contact[0] = 0;
    random_hex(c->reg_call_id, 25);
    random_hex(c->reg_tag, 17);
    if (!c->acct.server[0]) {
        set_reg(WATCH_SIP_NO_ACCOUNT, "");
    } else {
        set_reg(c->net_up ? WATCH_SIP_REGISTERING : WATCH_SIP_NO_NETWORK, "");
    }
}

/* Follows the switch and the account. Returns true when switched off and everything is wound up. */
static bool run_registration(void)
{
    lock();
    const bool wanted = s_enabled;
    const uint32_t gen = s_account_gen;
    unlock();
    const int64_t now = now_ms();

    if (!wanted || gen != c->gen) {
        if (!c->goodbye) {
            c->goodbye = now + GOODBYE_MS;
        }
        hangup(NULL);
        if (c->reg == REG_OK && c->net_up) {
            c->reg = REG_UNREGISTER;
            c->reg_tries = 0;
            set_reg(WATCH_SIP_REGISTERING, ""); /* no new calls from here on */
            send_register(true, "");
        }
        const bool busy = c->reg == REG_UNREGISTER || c->tx[TX_BYE].active || c->tx[TX_INVITE].active || c->in.wait_ack;
        if (busy && c->net_up && now < c->goodbye) {
            return false;
        }
        drop_call();
        drop_transactions();
        c->reg = REG_IDLE;
        c->goodbye = 0;
        if (!wanted) {
            return true;
        }
        load_account(gen);
        return false;
    }
    c->goodbye = 0;
    if (!c->acct.server[0] || !c->net_up) {
        return false;
    }
    if (c->reg == REG_IDLE || ((c->reg == REG_WAIT || c->reg == REG_OK) && now >= c->reg_at &&
                               !c->tx[TX_REGISTER].active)) {
        start_register();
    }
    return false;
}

static void poll_input(void)
{
    if (c->sock < 0) {
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
    for (int i = 0; i < 16 && c->sock >= 0; i++) {
        struct sockaddr_in src;
        socklen_t src_len = sizeof(src);
        /* Waits up to POLL_MS for the first one. One byte more than allowed, to notice what is too long. */
        const int len = recvfrom(c->sock, c->rx, sizeof(c->rx), i ? MSG_DONTWAIT : 0, (struct sockaddr *)&src, &src_len);
        if (len < 0) {
            if (i == 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                vTaskDelay(pdMS_TO_TICKS(POLL_MS)); /* do not spin on a broken socket */
            }
            break;
        }
        on_datagram(len, &src);
    }
    cmd_t cmd;
    while (xQueueReceive(s_queue, &cmd, 0) == pdTRUE) {
        on_command(&cmd);
    }
}

/* ---- Account from the SD card ------------------------------------------ */

#define ACCOUNT_FILE BOARD_SD_MOUNT "/sip.txt"

static bool valid_server(const char *server)
{
    return server[0] && !server[strspn(server, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:_")];
}

static void store_account(const account_t *a)
{
    settings_set_str("sip_server", a->server);
    settings_set_str("sip_user", a->user);
    settings_set_str("sip_pass", a->password);
    lock();
    s_account = *a;
    s_account_gen++;
    unlock();
}

/*
 * Reads server=, user= and password= lines. The file stays on the card, so remember which contents were taken
 * over: otherwise every start would undo what was changed in the settings since.
 */
static void import_account(void)
{
    const bool mounted = board_sd_mounted();
    if (!mounted && board_sd_mount() != ESP_OK) {
        return;
    }
    account_t a = {0};
    uint32_t sum = 2166136261u;
    FILE *f = fopen(ACCOUNT_FILE, "r");
    if (f) {
        char line[160];
        while (fgets(line, sizeof(line), f)) {
            for (const char *p = line; *p; p++) {
                sum = (sum ^ (uint8_t)*p) * 16777619u;
            }
            line[strcspn(line, "\r\n")] = 0;
            char *value = strchr(line, '=');
            if (!value) {
                continue;
            }
            *value++ = 0;
            char *key = line + strspn(line, " \t");
            key[strcspn(key, " \t")] = 0;
            value += strspn(value, " \t");
            for (size_t n = strlen(value); n && (value[n - 1] == ' ' || value[n - 1] == '\t'); n--) {
                value[n - 1] = 0;
            }
            if (!strcasecmp(key, "server")) {
                strlcpy(a.server, value, sizeof(a.server));
            } else if (!strcasecmp(key, "user")) {
                strlcpy(a.user, value, sizeof(a.user));
            } else if (!strcasecmp(key, "password")) {
                strlcpy(a.password, value, sizeof(a.password));
            }
        }
        fclose(f);
    }
    if (!mounted) {
        board_sd_unmount();
    }
    lock();
    const bool have_account = s_account.server[0];
    unlock();
    if (!valid_server(a.server) || !a.user[0] || (have_account && settings_get_int("sip_file", 0) == (int32_t)sum)) {
        return;
    }
    ESP_LOGI(TAG, "account taken from " ACCOUNT_FILE);
    store_account(&a);
    settings_set_int("sip_file", (int32_t)sum);
    settings_set_int("sip_on", 1);
    lock();
    s_enabled = true;
    unlock();
}

static void sip_task(void *arg)
{
    if (arg) {
        import_account();
    }
    c = heap_caps_calloc(1, sizeof(*c), MALLOC_CAP_SPIRAM);
    if (!c) {
        ESP_LOGE(TAG, "no memory");
        lock();
        s_enabled = false;
        s_task_running = false;
        s_pub.reg = WATCH_SIP_OFF;
        unlock();
        vTaskDelete(NULL);
        return;
    }
    c->sock = -1;
    c->call.rtp_sock = -1;
    c->gen = s_account_gen - 1; /* load it in the first round */
    random_hex(c->instance, sizeof(c->instance));
    ESP_LOGI(TAG, "started");

    while (true) {
        poll_input();
        check_network();
        const bool finished = run_registration();
        run_timers();
        if (!finished) {
            continue;
        }
        lock();
        const bool stop = !s_enabled; /* not switched on again meanwhile */
        if (stop) {
            s_task_running = false;
            s_pub.reg = WATCH_SIP_OFF;
            s_pub.reg_reason[0] = 0;
            s_pub.call = WATCH_CALL_IDLE;
            close_socket();
            free(c);
            c = NULL;
        }
        unlock();
        if (stop) {
            break;
        }
    }
    ESP_LOGI(TAG, "stopped");
    vTaskDelete(NULL);
}

static void ensure_task(bool import)
{
    lock();
    const bool start = !s_task_running;
    s_task_running = true;
    unlock();
    /* Internal memory: the import writes flash, which a stack in PSRAM does not survive. */
    if (start && xTaskCreate(sip_task, "sip", 7168, import ? (void *)1 : NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the task");
        lock();
        s_task_running = false;
        s_enabled = false;
        unlock();
    }
}

/* ---- Ringing, in the LVGL task ----------------------------------------- */

#define RING_TICK_MS 100
#define RING_CYCLE_MS 3000 /* 400 on, 200 off, 400 on, 2000 off */

static void ring_cb(lv_timer_t *timer)
{
    static uint32_t rung_id;
    static bool ringing, motor;
    static int64_t since;

    lock();
    const bool incoming = s_pub.call == WATCH_CALL_INCOMING;
    const uint32_t id = s_pub.id;
    unlock();

    if (incoming && (!ringing || id != rung_id)) {
        ringing = true;
        rung_id = id;
        since = now_ms();
        watch_screen_on();
        app_manager_launch("phone");
    } else if (!incoming) {
        ringing = false;
    }

    bool want = false;
    if (ringing) {
        const int64_t at = (now_ms() - since) % RING_CYCLE_MS;
        want = at < 400 || (at >= 600 && at < 1000);
        lv_display_trigger_activity(NULL); /* the screen stays lit while it rings */
    }
    if (watch_alert_active()) {
        motor = false; /* an alarm has the motor now and switches it itself */
    } else if (want != motor) {
        motor = want;
        board_vibrate(want);
    }
}

/* ---- Public functions -------------------------------------------------- */

void watch_sip_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(8, sizeof(cmd_t));
    if (!s_lock || !s_queue) {
        ESP_LOGE(TAG, "no memory");
        return;
    }
    settings_get_str("sip_server", s_account.server, sizeof(s_account.server), "");
    settings_get_str("sip_user", s_account.user, sizeof(s_account.user), "");
    settings_get_str("sip_pass", s_account.password, sizeof(s_account.password), "");
    s_volume = settings_get_int("sip_vol", 90);
    s_enabled = settings_get_int("sip_on", 0);
    s_pub.reg = s_enabled ? WATCH_SIP_NO_NETWORK : WATCH_SIP_OFF;

    board_lvgl_lock(0);
    lv_timer_create(ring_cb, RING_TICK_MS, NULL);
    board_lvgl_unlock();

    /* Always started: it looks for an account on the SD card, which is too slow to wait for here. */
    ensure_task(true);
}

void watch_sip_set_enabled(bool enable)
{
    if (!s_lock) {
        return;
    }
    settings_set_int("sip_on", enable);
    lock();
    s_enabled = enable;
    if (!s_task_running) {
        s_pub.reg = enable ? WATCH_SIP_REGISTERING : WATCH_SIP_OFF;
    }
    unlock();
    if (enable) {
        ensure_task(false);
    }
}

bool watch_sip_is_enabled(void)
{
    return s_enabled;
}

void watch_sip_set_account(const char *server, const char *user, const char *password)
{
    if (!s_lock) {
        return;
    }
    account_t a = {0};
    strlcpy(a.server, server ? server : "", sizeof(a.server));
    strlcpy(a.user, user ? user : "", sizeof(a.user));
    strlcpy(a.password, password ? password : "", sizeof(a.password));
    if (!valid_server(a.server)) {
        a.server[0] = 0; /* shows as "no account" */
    }
    store_account(&a);
}

void watch_sip_get_account(char *server, size_t server_len, char *user, size_t user_len)
{
    if (server_len) {
        server[0] = 0;
    }
    if (user_len) {
        user[0] = 0;
    }
    if (!s_lock) {
        return;
    }
    lock();
    strlcpy(server, s_account.server, server_len);
    strlcpy(user, s_account.user, user_len);
    unlock();
}

void watch_sip_get_status(watch_sip_status_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_lock) {
        return;
    }
    lock();
    out->reg = s_enabled ? s_pub.reg : WATCH_SIP_OFF;
    out->call = s_pub.call;
    strlcpy(out->peer, s_pub.peer, sizeof(out->peer));
    if (s_pub.call == WATCH_CALL_ENDED) {
        strlcpy(out->reason, s_pub.call_reason, sizeof(out->reason));
    } else if (s_pub.call == WATCH_CALL_IDLE && out->reg == WATCH_SIP_FAILED) {
        strlcpy(out->reason, s_pub.reg_reason, sizeof(out->reason));
    }
    out->talk_ms = s_pub.call == WATCH_CALL_ACTIVE ? now_ms() - s_pub.active_since : s_pub.talk_ms;
    out->muted = s_pub.muted;
    out->outgoing = s_pub.outgoing;
    unlock();
}

/* "+31 (0)20-123" dials as +31020123; names such as "front-door" stay as they are. */
static void clean_number(const char *in, char *out, size_t size)
{
    while (*in == ' ') {
        in++;
    }
    const bool digits = !in[strspn(in, "0123456789+*#() -./")];
    size_t n = 0;
    for (; *in && n + 1 < size; in++) {
        if ((digits && strchr("() -./", *in)) || (uint8_t)*in <= ' ') {
            continue;
        }
        out[n++] = *in;
    }
    out[n] = 0;
}

esp_err_t watch_sip_call(const char *number)
{
    cmd_t cmd = {.type = CMD_CALL};
    clean_number(number ? number : "", cmd.number, sizeof(cmd.number));
    if (!cmd.number[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock || !s_enabled || !claim_call(WATCH_CALL_DIALING, cmd.number)) {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    cmd.id = s_pub.id;
    unlock();
    if (xQueueSend(s_queue, &cmd, 0) != pdTRUE) {
        set_call(WATCH_CALL_IDLE, "");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static void send_command(cmd_type_t type)
{
    if (!s_lock) {
        return;
    }
    cmd_t cmd = {.type = type};
    lock();
    cmd.id = s_pub.id;
    unlock();
    xQueueSend(s_queue, &cmd, 0);
}

void watch_sip_answer(void)
{
    send_command(CMD_ANSWER);
}

void watch_sip_hangup(void)
{
    send_command(CMD_HANGUP);
}

void watch_sip_set_muted(bool muted)
{
    if (s_lock) {
        lock();
        s_pub.muted = muted;
        unlock();
    }
}

void watch_sip_dtmf(char digit)
{
    if (digit && strchr("0123456789*#", digit) && s_dtmf && call_state() == WATCH_CALL_ACTIVE) {
        xQueueSend(s_dtmf, &digit, 0);
    }
}

int watch_sip_volume_get(void)
{
    return s_volume;
}

void watch_sip_volume_set(int percent)
{
    s_volume = percent < 0 ? 0 : percent > 100 ? 100 : percent; /* the media task picks it up */
    settings_set_int("sip_vol", s_volume);
}

bool watch_sip_busy(void)
{
    if (!s_lock) {
        return false;
    }
    lock();
    const bool busy = (s_task_running && (s_pub.reg == WATCH_SIP_REGISTERING || s_pub.reg == WATCH_SIP_READY)) ||
                      s_pub.call != WATCH_CALL_IDLE;
    unlock();
    return busy;
}

void watch_sip_print_stats(void)
{
    printf("rtp %s: sent %u (%u failed), received %u, lost %u, late %u, concealed %u, resyncs %u, buffer %d ms\n",
           s_stats.codec[0] ? s_stats.codec : "-", (unsigned)s_stats.sent, (unsigned)s_stats.send_errors,
           (unsigned)s_stats.received, (unsigned)s_stats.lost, (unsigned)s_stats.late, (unsigned)s_stats.concealed,
           (unsigned)s_stats.resyncs, s_stats.depth_ms);
}
