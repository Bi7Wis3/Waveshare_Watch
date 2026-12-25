/*
 * Tests of components/watch_core/sip_proto.c, run on a PC from the top folder:
 *   cc -Wall -Wextra -fsanitize=address,undefined -Icomponents/watch_core -o /tmp/sip_test \
 *      tools/test/sip_proto_test.c components/watch_core/sip_proto.c -lm && /tmp/sip_test
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sip_proto.h"

static int s_failed;

static void check(bool ok, const char *name)
{
    printf("%s  %s\n", ok ? "PASS" : "FAIL", name);
    s_failed += !ok;
}

static sip_str_t str(const char *text)
{
    return (sip_str_t){text, strlen(text)};
}

static sip_msg_t s_msg;
static char s_text[SIP_MAX_MSG + 1];

static bool parse(const char *text)
{
    snprintf(s_text, sizeof(s_text), "%s", text);
    return sip_parse(&s_msg, s_text, strlen(s_text));
}

static bool param_is(sip_str_t value, const char *name, const char *want)
{
    sip_str_t v;
    return sip_param(value, name, &v) && sip_str_is(v, want);
}

/* ---- Digest ------------------------------------------------------------ */

static void test_digest(void)
{
    uint8_t sum[16];
    char hex[33];
    static const struct { const char *in, *out; } md5[] = { /* RFC 1321 */
        {"", "d41d8cd98f00b204e9800998ecf8427e"},
        {"message digest", "f96b697d7cb7938d525a2f31aaf161d0"},
        {"12345678901234567890123456789012345678901234567890123456789012345678901234567890",
         "57edf4a22be3c955ac49da2e2107b67a"},
    };
    bool ok = true;
    for (int i = 0; i < 3; i++) {
        sip_md5(md5[i].in, strlen(md5[i].in), sum);
        for (int j = 0; j < 16; j++) {
            snprintf(hex + 2 * j, 3, "%02x", sum[j]);
        }
        ok &= !strcmp(hex, md5[i].out);
    }
    check(ok, "MD5: RFC 1321 vectors");

    const char *nonce = "dcd98b7102dd2f0e8b11d0f600bfb0c093";
    sip_digest(hex, "Mufasa", "testrealm@host.com", "Circle Of Life", "GET", "/dir/index.html", nonce, 1, "0a4f113b");
    check(!strcmp(hex, "6629fae49393a05397450978507c4ef1"), "digest: RFC 2617 example with qop=auth");
    sip_digest(hex, "Mufasa", "testrealm@host.com", "Circle Of Life", "GET", "/dir/index.html", nonce, 1, NULL);
    check(!strcmp(hex, "670fd8c2df070c60b045671b8b24ff02"), "digest: the same without qop");
}

/* ---- REGISTER ---------------------------------------------------------- */

#define REG_HEAD "Via: SIP/2.0/UDP 192.168.1.23:5060;branch=z9hG4bKabc;received=203.0.113.9;rport=40123\r\n" \
    "From: <sip:watch@pbx>;tag=one\r\nTo: <sip:watch@pbx>;tag=two\r\nCall-ID: id1@w\r\nCSeq: 7 REGISTER\r\n"

static void test_register(void)
{
    char out[SIP_MAX_MSG];
    sip_buf_t b;
    const sip_request_t r = {.method = "REGISTER", .uri = "sip:pbx:5070", .ip = "192.168.1.23", .port = 5060,
                             .branch = "z9hG4bKabc", .route = "", .from = "<sip:watch@pbx>;tag=one",
                             .to = "<sip:watch@pbx>", .call_id = "id1@w", .cseq = 7};
    sip_buf_init(&b, out, sizeof(out));
    sip_put_request(&b, &r);
    sip_end(&b, NULL);
    check(!b.overflow && parse(out) && s_msg.request && sip_str_is(s_msg.method, "REGISTER") &&
          sip_str_is(s_msg.uri, "sip:pbx:5070") && s_msg.cseq == 7 && sip_str_is(s_msg.branch, "z9hG4bKabc") &&
          sip_str_is(s_msg.call_id, "id1@w") && s_msg.body.n == 0, "REGISTER: built and read back");
    sip_str_t v;
    check(sip_param(s_msg.via, "rport", &v) && v.n == 0, "REGISTER: Via asks for rport");

    check(parse("SIP/2.0 401 Unauthorized\r\n" REG_HEAD
                "WWW-Authenticate: Digest realm=\"pbx\", nonce=\"xyz\", algorithm=SHA-256, qop=\"auth\"\r\n"
                "WWW-Authenticate: Digest realm=\"pbx, main\",nonce=\"n1\",algorithm=MD5,qop=\"auth-int,auth\",opaque=\"op\",stale=TRUE\r\n"
                "Content-Length: 0\r\n\r\n") && !s_msg.request && s_msg.status == 401, "REGISTER 401: read");
    check(param_is(s_msg.via, "received", "203.0.113.9") && param_is(s_msg.via, "rport", "40123"),
          "REGISTER 401: our public address");
    sip_challenge_t ch;
    check(sip_challenge_parse(&s_msg, &ch) && !strcmp(ch.realm, "pbx, main") && !strcmp(ch.nonce, "n1") &&
          !strcmp(ch.opaque, "op") && ch.qop_auth && ch.stale && !ch.proxy, "REGISTER 401: MD5 challenge picked");
    char auth[1024], want[33];
    sip_digest(want, "watch", "pbx, main", "pw", "REGISTER", "sip:pbx", "n1", 1, "cn");
    check(sip_put_auth(auth, sizeof(auth), &ch, "watch", "pw", "REGISTER", "sip:pbx", 1, "cn") &&
          strstr(auth, want) && !strncmp(auth, "Authorization: Digest ", 22) && strstr(auth, "nc=00000001") &&
          strstr(auth, "opaque=\"op\"") && strstr(auth, "qop=auth,"), "REGISTER: login line");
    check(!sip_put_auth(auth, sizeof(auth), &ch, "wa\"tch", "pw", "REGISTER", "sip:pbx", 1, "cn"),
          "REGISTER: a quote in the user name is refused");

    check(parse("SIP/2.0 407 Proxy\r\n" REG_HEAD "Proxy-Authenticate: Digest realm=\"r\", nonce=\"n\"\r\n\r\n") &&
          sip_challenge_parse(&s_msg, &ch) && ch.proxy && !ch.qop_auth &&
          sip_put_auth(auth, sizeof(auth), &ch, "u", "p", "INVITE", "sip:x", 1, "cn") &&
          !strncmp(auth, "Proxy-Authorization: ", 21) && !strstr(auth, "qop"), "407 without qop");

    check(parse("SIP/2.0 200 OK\r\n" REG_HEAD
                "m: \"a, b\" <sip:x@1.2.3.4;x=1,2>;expires=60, <sip:watch@203.0.113.9:40123>;expires=120\r\nl: 0\r\n\r\n"),
          "REGISTER 200: read, compact names");
    sip_str_t list = sip_header(&s_msg, "Contact", 0), first, second, none;
    check(sip_list_next(&list, &first) && sip_list_next(&list, &second) && !sip_list_next(&list, &none) &&
          param_is(first, "expires", "60") && param_is(second, "expires", "120"), "REGISTER 200: list of contacts");
}

/* ---- INVITE ------------------------------------------------------------ */

#define SDP_ANSWER "v=0\r\no=- 1 1 IN IP4 10.0.0.2\r\ns=-\r\nc=IN IP4 10.0.0.2\r\nt=0 0\r\n" \
    "m=audio 4000 RTP/AVP 0 101\r\na=rtpmap:0 PCMU/8000\r\na=rtpmap:101 telephone-event/8000\r\na=ptime:20\r\n"

static void test_invite(void)
{
    char text[SIP_MAX_MSG], out[SIP_MAX_MSG], value[400];
    check(parse("INVITE sip:watch@192.168.1.23:5060 SIP/2.0\r\n"
                "v: SIP/2.0/UDP 10.0.0.1:5080;rport;branch=z9hG4bKtop, SIP/2.0/UDP 10.0.0.9;branch=z9hG4bKsecond\r\n"
                "VIA: SIP/2.0/UDP 10.0.0.3;branch=z9hG4bKthird\r\n"
                "Record-Route: <sip:p2;lr>, <sip:p1;lr>\r\nRecord-Route: <sip:p0;lr>\r\n"
                "f: \"J\\\"o; <x>\" <sip:+31%2320@10.0.0.1;user=phone>;tag=their\r\nt: <sip:watch@pbx>\r\n"
                "i: call-9\r\nCSeq: 22  INVITE\r\nm: <sip:bob@10.0.0.7:5090;transport=udp>\r\n"
                "Subject: folded\r\n  line\r\nMax-Forwards: 70\r\nContent-Length: 0\r\n\r\n") &&
          sip_str_is(s_msg.branch, "z9hG4bKtop") && sip_str_is(s_msg.cseq_method, "INVITE") && s_msg.cseq == 22 &&
          param_is(s_msg.from, "tag", "their"), "INVITE: compact names, several Via, quoted name");
    sip_addr_t addr;
    check(sip_addr_parse(s_msg.from, &addr) && sip_str_is(addr.user, "+31%2320") && sip_str_is(addr.host, "10.0.0.1"),
          "INVITE: From taken apart");
    sip_addr_number(&addr, value, sizeof(value));
    check(!strcmp(value, "+31#20"), "INVITE: number to dial back");
    check(sip_addr_parse(sip_header(&s_msg, "Contact", 0), &addr) && addr.port == 5090 &&
          sip_str_is(addr.uri, "sip:bob@10.0.0.7:5090;transport=udp"), "INVITE: Contact");
    check(sip_route_set(&s_msg, false, value, sizeof(value)) &&
          !strcmp(value, "Route: <sip:p2;lr>, <sip:p1;lr>, <sip:p0;lr>\r\n"), "route set of the called side");
    check(sip_route_set(&s_msg, true, value, sizeof(value)) &&
          !strcmp(value, "Route: <sip:p0;lr>, <sip:p1;lr>, <sip:p2;lr>\r\n"), "route set of the calling side");
    check(!sip_route_set(&s_msg, true, value, 20) && !value[0], "route set that does not fit");

    /* The answers to it. */
    static sip_msg_t request;
    static char kept[SIP_MAX_MSG + 1];
    memcpy(kept, s_text, sizeof(kept));
    sip_parse(&request, kept, strlen(kept));
    sip_buf_t b;
    sip_buf_init(&b, out, sizeof(out));
    sip_put_response(&b, &request, 180, "Ringing", "ours", "10.0.0.1", 6000);
    sip_end(&b, NULL);
    check(!b.overflow && parse(out) && s_msg.status == 180 && param_is(s_msg.to, "tag", "ours") &&
          param_is(s_msg.via, "received", "10.0.0.1") && param_is(s_msg.via, "rport", "6000") &&
          sip_str_is(s_msg.branch, "z9hG4bKtop"), "INVITE 180: built and read back, received and rport filled in");
    sip_str_t vias = sip_header(&s_msg, "Via", 0), via;
    check(sip_list_next(&vias, &via) && sip_list_next(&vias, &via) && param_is(via, "branch", "z9hG4bKsecond") &&
          param_is(sip_header(&s_msg, "Via", 1), "branch", "z9hG4bKthird"), "INVITE 180: every Via, in order");

    sip_sdp_t sdp;
    sip_buf_init(&b, out, sizeof(out));
    sip_put_response(&b, &request, 200, "OK", "ours", "10.0.0.1", 6000);
    sip_end(&b, SDP_ANSWER);
    check(!b.overflow && parse(out) && s_msg.body.n == strlen(SDP_ANSWER) && sip_sdp_parse(s_msg.body, &sdp) &&
          sdp.port == 4000 && sdp.ip[0] == 10 && sdp.ip[3] == 2, "INVITE 200 with SDP: built and read back");

    snprintf(text, sizeof(text), "BYE sip:watch@1.2.3.4 SIP/2.0\nVia: SIP/2.0/UDP h;branch=z9hG4bKb\nFrom: <sip:a@b>;tag=x\n"
             "To: <sip:c@d>;tag=y\nCall-ID: q\nCSeq: 3 BYE\n\n");
    check(parse(text) && sip_str_is(s_msg.method, "BYE") && param_is(s_msg.to, "tag", "y"), "BYE: read, bare line feeds");
    sip_buf_init(&b, out, sizeof(out));
    sip_put_response(&b, &s_msg, 200, "OK", "z", "9.9.9.9", 5);
    sip_end(&b, NULL);
    check(parse(out) && param_is(s_msg.to, "tag", "y") && !strstr(out, "tag=z") && !strstr(out, "rport"),
          "BYE 200: keeps their tag, no rport unasked");
    sip_buf_init(&b, out, 40);
    sip_put_response(&b, &request, 200, "OK", "ours", "10.0.0.1", 6000);
    check(b.overflow && b.len < 40, "a message that does not fit is marked");
}

/* ---- Bad input --------------------------------------------------------- */

#define MIN_HEAD "Via: SIP/2.0/UDP h;branch=b\r\nFrom: <sip:a@b>\r\nTo: <sip:c@d>\r\nCall-ID: q\r\n"

static void test_hostile(void)
{
    static const char *const bad[] = {
        "", "\r\n\r\n", "INVITE\r\n\r\n", "INVITE sip:a SIP/2.0\r\n\r\n", "HELLO sip:a HTTP/1.1\r\n" MIN_HEAD "\r\n",
        "INVITE sip:a SIP/2.0\r\n" MIN_HEAD "CSeq: 1 INVITE\r\n",                      /* never ends */
        "INVITE sip:a SIP/2.0\r\n" MIN_HEAD "CSeq: 1 BYE\r\n\r\n",                     /* methods differ */
        "INVITE sip:a SIP/2.0\r\n" MIN_HEAD "CSeq: 99999999999 INVITE\r\n\r\n",
        "INVITE sip:a SIP/2.0\r\n" MIN_HEAD "CSeq: 1 INVITE\r\nContent-Length: 5\r\n\r\nabc",
        "INVITE sip:a SIP/2.0\r\n" MIN_HEAD "CSeq: 1 INVITE\r\nContent-Length: -1\r\n\r\nabc",
        "INVITE sip:a SIP/2.0\r\n" MIN_HEAD "CSeq: 1 INVITE\r\nno colon\r\n\r\n",
        "INVITE sip:a SIP/2.0\r\n" MIN_HEAD "CSeq: 1 INVITE\r\nX: a\rb\r\n\r\n",
        "SIP/2.0 99 Low\r\n" MIN_HEAD "CSeq: 1 INVITE\r\n\r\n", "SIP/2.0 2000 X\r\n" MIN_HEAD "CSeq: 1 INVITE\r\n\r\n",
    };
    bool ok = true;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        if (parse(bad[i])) {
            printf("      accepted bad message %d\n", (int)i);
            ok = false;
        }
    }
    check(ok, "malformed messages are refused");
    static char big[SIP_MAX_MSG + 100];
    memset(big, 'a', sizeof(big));
    check(!sip_parse(&s_msg, big, sizeof(big)), "an oversized message is refused");

    sip_addr_t addr;
    check(!sip_addr_parse(str("<sip:a@b"), &addr) && !sip_addr_parse(str("<sip:a@b:99999>"), &addr) &&
          !sip_addr_parse(str("http://x"), &addr) && !sip_addr_parse(str("\"x <sip:a@b>"), &addr) &&
          !sip_addr_parse(str("<sip:a@>"), &addr), "malformed addresses are refused");
    char label[5];
    sip_addr_parse(str("<sip:ab%C3%A9%C3%A9@h>"), &addr);
    sip_addr_number(&addr, label, sizeof(label));
    check(!strcmp(label, "ab\xC3\xA9"), "a number is cut between characters");
    char escaped[40];
    check(sip_escape_user("*21#a b", escaped, sizeof(escaped)) && !strcmp(escaped, "*21%23a%20b"), "a number is escaped");

    /* Damage good messages at random; the sanitizers watch for reads and writes out of bounds. */
    static const char *const seeds[] = {
        "SIP/2.0 401 U\r\n" REG_HEAD "WWW-Authenticate: Digest realm=\"p\\\", x\",nonce=\"n1\",qop=\"auth\"\r\n\r\n",
        "INVITE sip:w@1.2.3.4 SIP/2.0\r\n" MIN_HEAD "CSeq: 1 INVITE\r\nContact: \"x\" <sip:u%41@1.2.3.4:5;lr>;q=1\r\n"
        "Record-Route: <sip:a;lr>,<sip:b>\r\nContent-Type: application/sdp\r\n\r\n" SDP_ANSWER,
    };
    srand(1);
    for (int i = 0; i < 200000; i++) {
        const char *seed = seeds[i % 2];
        size_t len = strlen(seed);
        char *copy = malloc(len); /* the exact size, so one byte too far is noticed */
        memcpy(copy, seed, len);
        for (int n = rand() % 6; n >= 0; n--) {
            copy[rand() % len] = "\r\n\"<>;,:= \\%\0@a1"[rand() % 17];
        }
        if (rand() % 4 == 0) {
            len = rand() % len;
        }
        sip_challenge_t ch;
        sip_sdp_t sdp;
        char out[SIP_MAX_MSG], small[24];
        sip_buf_t b;
        if (sip_parse(&s_msg, copy, len)) {
            sip_challenge_parse(&s_msg, &ch);
            if (sip_addr_parse(sip_header(&s_msg, "Contact", 0), &addr)) {
                sip_addr_number(&addr, small, sizeof(small));
            }
            sip_route_set(&s_msg, i & 4, small, sizeof(small));
            sip_buf_init(&b, out, sizeof(out));
            sip_put_response(&b, &s_msg, 200, "OK", "t", "1.2.3.4", 1);
            if (sip_sdp_parse(s_msg.body, &sdp)) {
                sip_sdp_build(out, sizeof(out), "1.2.3.4", 4, 1, 1, &sdp);
            }
        }
        free(copy);
    }
    check(true, "200000 damaged messages survived");
}

/* ---- SDP --------------------------------------------------------------- */

static void test_sdp(void)
{
    sip_sdp_t s;
    char out[1024];
    int pt;
    check(sip_sdp_build(out, sizeof(out), "192.168.1.23", 12000, 5, 1, NULL) && sip_sdp_parse(str(out), &s) &&
          s.port == 12000 && s.pcma_pt == 8 && s.pcmu_pt == 0 && s.dtmf_pt == 101 && s.ptime == 20 &&
          s.first == SIP_CODEC_PCMA && s.dir == SIP_SENDRECV, "our offer: built and read back");
    check(sip_sdp_parse(str(SDP_ANSWER), &s) && sip_sdp_choose(&s, true, &pt) == SIP_CODEC_PCMU && pt == 0 &&
          s.dtmf_pt == 101, "answer with PCMU only");

    #define C "v=0\r\nc=IN IP4 10.0.0.2\r\n"
    check(sip_sdp_parse(str(C "m=audio 4000 RTP/AVP 0 9 8 96\r\na=rtpmap:96 telephone-event/8000\r\n"), &s) &&
          sip_sdp_choose(&s, false, &pt) == SIP_CODEC_PCMA && pt == 8 && s.dtmf_pt == 96, "offer: PCMA before PCMU");
    check(sip_sdp_choose(&s, true, &pt) == SIP_CODEC_PCMU, "answer: their first choice");
    check(sip_sdp_build(out, sizeof(out), "1.1.1.1", 6000, 5, 1, &s) && strstr(out, "m=audio 6000 RTP/AVP 8 96\r\n") &&
          strstr(out, "a=rtpmap:96 telephone-event/8000"), "our answer uses their key press type");
    check(sip_sdp_parse(str(C "m=audio 4000 RTP/AVP 9 18\r\n"), &s) && sip_sdp_choose(&s, false, NULL) == SIP_CODEC_NONE &&
          !sip_sdp_build(out, sizeof(out), "1.1.1.1", 6000, 5, 1, &s), "no common codec");
    check(sip_sdp_parse(str(C "a=sendonly\r\nm=video 5000 RTP/AVP 97\r\na=inactive\r\nm=audio 4000 RTP/AVP 8\r\n"
                              "c=IN IP4 10.0.0.3\r\n"), &s) && s.dir == SIP_SENDONLY && s.ip[3] == 3 && s.audio_index == 1 &&
          s.dtmf_pt == -1 && sip_sdp_build(out, sizeof(out), "1.1.1.1", 6000, 5, 1, &s) &&
          strstr(out, "m=video 0 RTP/AVP 97\r\nm=audio 6000 RTP/AVP 8\r\n") && strstr(out, "a=recvonly") &&
          !strstr(out, "telephone-event"), "hold and a refused video line");
    check(sip_sdp_parse(str("v=0\r\nc=IN IP4 0.0.0.0\r\nm=audio 4000 RTP/AVP 8\r\na=inactive\r\n"), &s) && s.ip[0] == 0 &&
          s.dir == SIP_INACTIVE, "hold the old way");
    check(!sip_sdp_parse(str("v=0\r\nm=audio 4000 RTP/AVP 8\r\n"), &s) &&
          !sip_sdp_parse(str(C "m=audio 70000 RTP/AVP 8\r\n"), &s) && !sip_sdp_parse(str(C "m=audio 0 RTP/AVP 8\r\n"), &s) &&
          !sip_sdp_parse(str(C "m=audio 4000 RTP/SAVP 8\r\n"), &s) &&
          !sip_sdp_parse(str("c=IN IP4 1.2.3.999\r\nm=audio 4000 RTP/AVP 8\r\n"), &s), "unusable SDP is refused");
}

/* ---- G.711 ------------------------------------------------------------- */

static void test_g711(void)
{
    int worst_a = 0, worst_u = 0;
    bool a_ok = true, u_ok = true;
    for (int v = -32768; v <= 32767; v++) {
        const int a = abs(sip_alaw_decode(sip_alaw_encode(v)) - v), u = abs(sip_ulaw_decode(sip_ulaw_encode(v)) - v);
        const int size = abs(v);
        /* Half a step: 1/32 of the value for A-law and of value + 132 for mu-law; clipping at the very top. */
        a_ok &= a <= (size < 512 ? 16 : size / 32 + 8);
        u_ok &= u <= (size > 32635 ? 644 : (size + 132) / 32 + 4);
        worst_a = a > worst_a ? a : worst_a;
        worst_u = u > worst_u ? u : worst_u;
    }
    printf("      largest error: A-law %d, mu-law %d\n", worst_a, worst_u);
    check(a_ok, "A-law: error within half a step for all 65536 values");
    check(u_ok, "mu-law: error within half a step for all 65536 values");
    bool stable = true;
    for (int i = 0; i < 256; i++) {
        stable &= sip_alaw_encode(sip_alaw_decode(i)) == i && (i == 0x7F || sip_ulaw_encode(sip_ulaw_decode(i)) == i);
    }
    check(stable, "every code comes back as itself");
    check(sip_alaw_encode(0) == 0xD5 && sip_ulaw_encode(0) == 0xFF && sip_alaw_decode(0xAA) == 32256 &&
          sip_ulaw_decode(0x80) == 32124 && sip_alaw_decode(0x2A) == -32256, "known G.711 values");
}

/* ---- RTP --------------------------------------------------------------- */

static void test_rtp(void)
{
    uint8_t p[64] = {0};
    const sip_rtp_t h = {.marker = true, .pt = 101, .seq = 0xFFFE, .ts = 0xDEADBEEF, .ssrc = 0x01020304};
    sip_rtp_pack(&h, p);
    static const uint8_t want[12] = {0x80, 0xE5, 0xFF, 0xFE, 0xDE, 0xAD, 0xBE, 0xEF, 1, 2, 3, 4};
    check(!memcmp(p, want, 12), "RTP header: bytes on the wire");
    sip_rtp_t r;
    check(sip_rtp_parse(&r, p, 32) && r.marker && r.pt == 101 && r.seq == h.seq && r.ts == h.ts && r.ssrc == h.ssrc &&
          r.payload_len == 20 && r.payload == p + 12, "RTP header: read back");
    p[0] = 0x80 | 0x20 | 0x10 | 1; /* padding, extension, one contributing source */
    p[18] = 0;
    p[19] = 1;
    p[39] = 4;
    check(sip_rtp_parse(&r, p, 40) && r.payload == p + 24 && r.payload_len == 12, "RTP: extension and padding");
    p[18] = 0xFF;
    check(!sip_rtp_parse(&r, p, 40) && !sip_rtp_parse(&r, p, 11) && !sip_rtp_parse(&r, p, 17), "RTP: lengths that lie");
    p[18] = 0;
    p[39] = 41;
    check(!sip_rtp_parse(&r, p, 40), "RTP: more padding than packet");
    uint8_t e[4];
    check(sip_dtmf_pack('#', true, 640, e) && e[0] == 11 && e[1] == 0x8A && e[2] == 2 && e[3] == 0x80 &&
          !sip_dtmf_pack('x', false, 1, e) && !sip_dtmf_pack(0, false, 1, e), "key press payload");
}

/* ---- Jitter buffer ----------------------------------------------------- */

static sip_jb_t s_jb;

static void put_frame(int n, int value)
{
    int16_t pcm[SIP_FRAME];
    for (int i = 0; i < SIP_FRAME; i++) {
        pcm[i] = value;
    }
    sip_jb_count(&s_jb, 65530 + n);
    sip_jb_put(&s_jb, 1, 0xFFFFFF00u + n * SIP_FRAME, pcm, SIP_FRAME); /* both counters wrap around */
}

static int get_frame(void)
{
    int16_t pcm[SIP_FRAME];
    sip_jb_get(&s_jb, pcm);
    return pcm[SIP_FRAME / 2];
}

static void test_jitter(void)
{
    sip_jb_init(&s_jb, 60, 160);
    check(get_frame() == 0 && s_jb.concealed == 0, "jitter: silence before the first packet");
    put_frame(0, 1000);
    bool ok = sip_jb_depth_ms(&s_jb) == 80;
    for (int i = 0; i < 3; i++) {
        ok &= get_frame() == 0;
        put_frame(i + 1, 1000 * (i + 2));
    }
    for (int i = 0; i < 20; i++) {
        ok &= get_frame() == 1000 * (i + 1);
        put_frame(i + 4, 1000 * (i + 5));
    }
    check(ok && s_jb.lost == 0 && s_jb.late == 0, "jitter: 60 ms delay, steady stream, counters wrap");

    sip_jb_init(&s_jb, 60, 160);
    put_frame(0, 4000);
    put_frame(2, 4002);
    put_frame(1, 4001);
    put_frame(4, 4004); /* 3 is lost */
    get_frame(), get_frame(), get_frame();
    ok = get_frame() == 4000 && get_frame() == 4001 && get_frame() == 4002;
    check(ok, "jitter: put back in order");
    check(get_frame() == 4002 * 3 / 4 && get_frame() == 4004 && s_jb.lost == 1, "jitter: a lost frame is covered up");
    ok = get_frame() == 4004 * 3 / 4 && get_frame() == 2002 && get_frame() == 1001 && get_frame() == 0 && get_frame() == 0;
    check(ok, "jitter: a gap fades to silence");
    put_frame(5, 1);
    check(s_jb.late == 1 && get_frame() == 0, "jitter: a late frame is dropped");
    for (int i = 6; i < 9; i++) {
        put_frame(i, 7);
    }
    check(s_jb.resyncs == 1 && sip_jb_depth_ms(&s_jb) == 80, "jitter: starts over when all are late");
    put_frame(500, 9);
    check(s_jb.resyncs == 2 && sip_jb_depth_ms(&s_jb) == 80, "jitter: starts over at a jump in time");

    /* The delay has grown so much that every third frame just misses its turn, but never several in a row. */
    sip_jb_init(&s_jb, 60, 160);
    put_frame(0, 5);
    for (int i = 0; i < 4; i++) {
        get_frame();
    }
    int played_well = 0;
    for (int i = 1; i <= 60; i++) {
        if (i % 3) {
            put_frame(i, 5);
            played_well += get_frame() == 5;
        } else {
            get_frame();
            put_frame(i, 5);
        }
    }
    check(s_jb.resyncs == 1 && s_jb.late <= 5 && sip_jb_depth_ms(&s_jb) >= 40 && played_well >= 30,
          "jitter: starts over when many are late, though not in a row");

    sip_jb_init(&s_jb, 60, 160);
    for (int i = 0; i < 6; i++) {
        put_frame(i, i);
    }
    check(sip_jb_depth_ms(&s_jb) == 60 && get_frame() == 3, "jitter: skips ahead when too much waits");
}

/* ---- Resampling -------------------------------------------------------- */

static double level(const int16_t *pcm, int n)
{
    double sum = 0;
    for (int i = 0; i < n; i++) {
        sum += (double)pcm[i] * pcm[i];
    }
    return sqrt(sum / n);
}

/* Gain in dB of a tone at `hz` through the 16 -> 8 kHz conversion, in pieces as the call does it. */
static double down_gain(double hz)
{
    static int16_t in[16000], out[8000];
    for (int i = 0; i < 16000; i++) {
        in[i] = lrint(10000 * sin(2 * M_PI * hz * i / 16000));
    }
    sip_resampler_t r = {0};
    for (int i = 0; i < 8000; i += SIP_FRAME) {
        sip_down2(&r, in + 2 * i, out + i, SIP_FRAME);
    }
    return 20 * log10((level(out + 160, 7680) + 1e-9) / (10000 / sqrt(2)));
}

static void test_resample(void)
{
    const double pass = down_gain(1000), high = down_gain(3300), stop = down_gain(6000);
    printf("      down: 1 kHz %.2f dB, 3.3 kHz %.2f dB, 6 kHz %.1f dB\n", pass, high, stop);
    check(fabs(pass) < 0.1 && fabs(high) < 0.5, "down: speech passes");
    check(stop < -60, "down: 6 kHz is removed");

    static int16_t in[8000], out[16000];
    for (int i = 0; i < 8000; i++) {
        in[i] = lrint(10000 * sin(2 * M_PI * 1000 * i / 8000));
    }
    sip_resampler_t r = {0};
    for (int i = 0; i < 8000; i += SIP_FRAME) {
        sip_up2(&r, in + i, SIP_FRAME, out + 2 * i);
    }
    /* What is left after taking the best fitting 1 kHz tone away: the mirror tone at 7 kHz and noise. */
    double re = 0, im = 0, rest = 0;
    const int from = 320, n = 14400;
    for (int i = from; i < from + n; i++) {
        re += out[i] * cos(2 * M_PI * i / 16) * 2 / n;
        im += out[i] * sin(2 * M_PI * i / 16) * 2 / n;
    }
    for (int i = from; i < from + n; i++) {
        const double e = out[i] - re * cos(2 * M_PI * i / 16) - im * sin(2 * M_PI * i / 16);
        rest += e * e / n;
    }
    const double gain = 20 * log10(hypot(re, im) / 10000), noise = 20 * log10(sqrt(rest) / 7071);
    printf("      up: 1 kHz %.2f dB, everything else %.1f dB\n", gain, noise);
    check(fabs(gain) < 0.1 && noise < -60, "up: a clean tone");
}

int main(void)
{
    test_digest();
    test_register();
    test_invite();
    test_hostile();
    test_sdp();
    test_g711();
    test_rtp();
    test_jitter();
    test_resample();
    printf("%s: %d failed\n", s_failed ? "FAIL" : "PASS", s_failed);
    return s_failed ? 1 : 0;
}
