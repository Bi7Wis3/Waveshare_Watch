/*
 * The parts of a SIP phone that need no hardware and no operating system: SIP messages, digest login, SDP,
 * G.711, RTP headers, the jitter buffer and 8/16 kHz conversion. Plain C, so tools/test/ can run it on a PC.
 *
 * Everything that is parsed here comes from the network and is not trusted: text is handled as slices with
 * a length, and copies into fixed buffers report when something did not fit.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- Text slices ------------------------------------------------------- */

typedef struct {
    const char *p; /* not terminated; NULL when absent */
    size_t n;
} sip_str_t;

bool sip_str_is(sip_str_t s, const char *text);  /* exact */
bool sip_str_isi(sip_str_t s, const char *text); /* ignoring case */
/* Always terminates `out`. False when the text did not fit (it is cut short then). */
bool sip_str_copy(char *out, size_t size, sip_str_t s);
bool sip_str_uint(sip_str_t s, uint32_t *out); /* digits only, no overflow */
bool sip_parse_ip4(sip_str_t s, uint8_t out[4]);

/* ---- Reading messages -------------------------------------------------- */

#define SIP_MAX_MSG 4096 /* larger messages are refused */
#define SIP_MAX_HEADERS 64

typedef struct {
    sip_str_t name, value;
} sip_header_t;

typedef struct {
    bool request;
    sip_str_t method, uri; /* requests */
    int status;            /* responses */
    sip_header_t headers[SIP_MAX_HEADERS];
    int header_count;
    sip_str_t body;
    /* The headers every message must have. */
    sip_str_t via; /* the topmost one */
    sip_str_t branch;
    sip_str_t from, to, call_id;
    uint32_t cseq;
    sip_str_t cseq_method;
} sip_msg_t;

/* Joins folded header lines in `buf` and fills `msg` with slices into it. False for anything malformed. */
bool sip_parse(sip_msg_t *msg, char *buf, size_t len);
/* The index-th header with this (long) name; compact forms match too. p is NULL when there is none. */
sip_str_t sip_header(const sip_msg_t *msg, const char *name, int index);
/* Takes the next item off a comma separated header value. */
bool sip_list_next(sip_str_t *rest, sip_str_t *item);
/* A parameter behind the address or value: tag, branch, rport, ... `out` is empty for one without a value. */
bool sip_param(sip_str_t value, const char *name, sip_str_t *out);

typedef struct {
    sip_str_t display, uri, user, host;
    uint16_t port; /* 0 when not given */
} sip_addr_t;

/* "Bob" <sip:bob@host:5060>;tag=x, or a bare sip:bob@host */
bool sip_addr_parse(sip_str_t value, sip_addr_t *out);
/* The user part (the number to dial back), unescaped and with only printable text; "Unknown" when empty. */
void sip_addr_number(const sip_addr_t *addr, char *out, size_t size);

/* ---- Writing messages -------------------------------------------------- */

typedef struct {
    char *p;
    size_t cap, len;
    bool overflow; /* something did not fit: do not send */
} sip_buf_t;

void sip_buf_init(sip_buf_t *b, char *p, size_t cap);
void sip_put(sip_buf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

typedef struct {
    const char *method, *uri;
    const char *ip; /* ours, for Via */
    uint16_t port;
    const char *branch;
    const char *route; /* complete Route header lines, or "" */
    const char *from, *to, *call_id;
    uint32_t cseq;
} sip_request_t;

/* Start line and the common headers. Add more with sip_put(), then sip_end(). */
void sip_put_request(sip_buf_t *b, const sip_request_t *r);
/* The same for an answer to `req`; to_tag may be NULL. The sender's real address goes into the top Via. */
void sip_put_response(sip_buf_t *b, const sip_msg_t *req, int code, const char *reason, const char *to_tag,
                      const char *src_ip, uint16_t src_port);
/* Content headers, the empty line and the body (SDP, or NULL for none). */
void sip_end(sip_buf_t *b, const char *sdp);
/* Copies all Record-Route entries as one Route header line; reversed for the side that made the call. */
bool sip_route_set(const sip_msg_t *msg, bool reversed, char *out, size_t size);
/* Escapes what may not stand in the user part of a SIP address, for example # */
bool sip_escape_user(const char *user, char *out, size_t size);

/* ---- Digest login (RFC 2617, MD5) -------------------------------------- */

void sip_md5(const void *data, size_t len, uint8_t out[16]);

typedef struct {
    char realm[128], nonce[256], opaque[128];
    bool qop_auth;
    bool stale;
    bool proxy; /* from a 407 */
} sip_challenge_t;

/* Finds an MD5 challenge in a 401 or 407. */
bool sip_challenge_parse(const sip_msg_t *msg, sip_challenge_t *out);
/* `cnonce` NULL = without qop. */
void sip_digest(char out[33], const char *user, const char *realm, const char *password, const char *method,
                const char *uri, const char *nonce, uint32_t nc, const char *cnonce);
/* The complete Authorization or Proxy-Authorization header line. */
bool sip_put_auth(char *out, size_t size, const sip_challenge_t *c, const char *user, const char *password,
                  const char *method, const char *uri, uint32_t nc, const char *cnonce);

/* ---- SDP --------------------------------------------------------------- */

typedef enum { SIP_CODEC_NONE, SIP_CODEC_PCMA, SIP_CODEC_PCMU } sip_codec_t;
typedef enum { SIP_SENDRECV, SIP_SENDONLY, SIP_RECVONLY, SIP_INACTIVE } sip_dir_t;

#define SIP_SDP_MEDIA 6
#define SIP_DTMF_PT 101 /* what we offer */

typedef struct {
    uint8_t ip[4]; /* 0.0.0.0 = on hold (the old way) */
    uint16_t port;
    int pcma_pt, pcmu_pt, dtmf_pt; /* payload types, -1 when not listed */
    sip_codec_t first;             /* the one listed first */
    int ptime;                     /* 0 when not given */
    sip_dir_t dir;                 /* as seen by the other side */
    /* Every media line has to come back in an answer, in the same order. */
    int media_count, audio_index;
    struct {
        char kind[16], proto[24], format[16];
    } media[SIP_SDP_MEDIA];
} sip_sdp_t;

/* False when there is no plain RTP audio stream in it. */
bool sip_sdp_parse(sip_str_t body, sip_sdp_t *out);
/* Offers: PCMA before PCMU. Answers: what the other side put first. Gives the payload type too. */
sip_codec_t sip_sdp_choose(const sip_sdp_t *sdp, bool is_answer, int *pt);
/* `offer` NULL writes our offer, otherwise the answer to it. */
bool sip_sdp_build(char *out, size_t size, const char *ip, uint16_t port, uint32_t session, uint32_t version,
                   const sip_sdp_t *offer);

/* ---- G.711 ------------------------------------------------------------- */

uint8_t sip_alaw_encode(int16_t pcm);
int16_t sip_alaw_decode(uint8_t v);
uint8_t sip_ulaw_encode(int16_t pcm);
int16_t sip_ulaw_decode(uint8_t v);

/* ---- RTP --------------------------------------------------------------- */

#define SIP_RTP_HEADER 12

typedef struct {
    bool marker;
    uint8_t pt;
    uint16_t seq;
    uint32_t ts, ssrc;
    const uint8_t *payload; /* after parsing */
    size_t payload_len;
} sip_rtp_t;

void sip_rtp_pack(const sip_rtp_t *h, uint8_t out[SIP_RTP_HEADER]);
bool sip_rtp_parse(sip_rtp_t *h, const uint8_t *data, size_t len);
/* RFC 4733 event for 0-9 * # A-D; false for other characters. */
bool sip_dtmf_pack(char digit, bool end, uint16_t duration, uint8_t out[4]);

/* ---- Jitter buffer ----------------------------------------------------- */

/*
 * Holds decoded 8 kHz samples by their RTP time, so packets of any length may arrive in any order. Reading
 * takes 20 ms at a time and always succeeds: what is missing is the last good frame again, fading out.
 */
#define SIP_FRAME 160
#define SIP_JB_RING 4096 /* samples, a power of two: 512 ms */
/* A late packet adds 8 to a score, one in time takes 1 off. At this score the delay has grown and the buffer
   starts over: after 4 late ones in a row, or when more than about one in nine keeps coming late. */
#define SIP_JB_LATE_RESYNC 32

typedef struct {
    int target, max; /* samples */
    bool started, seq_started;
    uint32_t ssrc;
    uint32_t play_ts, newest_ts; /* next sample to play; just past the newest one held */
    int late_score, conceal_run;
    uint16_t max_seq;
    uint32_t received, lost, late, concealed, resyncs;
    int16_t last[SIP_FRAME];
    int16_t pcm[SIP_JB_RING];
    uint8_t valid[SIP_JB_RING];
} sip_jb_t;

void sip_jb_init(sip_jb_t *jb, int target_ms, int max_ms);
void sip_jb_count(sip_jb_t *jb, uint16_t seq); /* for every packet, also those without audio */
void sip_jb_put(sip_jb_t *jb, uint32_t ssrc, uint32_t ts, const int16_t *pcm, size_t n);
void sip_jb_get(sip_jb_t *jb, int16_t out[SIP_FRAME]);
int sip_jb_depth_ms(const sip_jb_t *jb);

/* ---- 16 kHz <-> 8 kHz -------------------------------------------------- */

#define SIP_FIR_TAPS 31

typedef struct {
    int16_t hist[SIP_FIR_TAPS - 1]; /* zeroed at the start of a stream */
} sip_resampler_t;

#define SIP_RESAMPLE_MAX 160 /* the most 8 kHz samples per call */
void sip_down2(sip_resampler_t *r, const int16_t *in, int16_t *out, size_t out_n); /* reads 2 * out_n */
void sip_up2(sip_resampler_t *r, const int16_t *in, size_t in_n, int16_t *out);    /* writes 2 * in_n */
