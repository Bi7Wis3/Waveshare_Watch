/*
 * SIP messages, digest login, SDP, G.711, RTP, the jitter buffer and resampling. See sip_proto.h.
 * No ESP-IDF or FreeRTOS in here: tools/test/ builds this file on a PC.
 */
#include "sip_proto.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* ---- Text slices ------------------------------------------------------- */

static const sip_str_t NONE = {NULL, 0};

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

static bool is_space(char c)
{
    return c == ' ' || c == '\t';
}

static bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static sip_str_t slice(const char *p, size_t n)
{
    return (sip_str_t){p, n};
}

static sip_str_t trim(sip_str_t s)
{
    while (s.n && is_space(s.p[0])) {
        s.p++;
        s.n--;
    }
    while (s.n && is_space(s.p[s.n - 1])) {
        s.n--;
    }
    return s;
}

bool sip_str_is(sip_str_t s, const char *text)
{
    return s.p && strlen(text) == s.n && memcmp(s.p, text, s.n) == 0;
}

static bool starts_with(sip_str_t s, const char *text)
{
    const size_t n = strlen(text);
    if (s.n < n) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (lower(s.p[i]) != lower(text[i])) {
            return false;
        }
    }
    return true;
}

bool sip_str_isi(sip_str_t s, const char *text)
{
    return s.p && strlen(text) == s.n && starts_with(s, text);
}

bool sip_str_copy(char *out, size_t size, sip_str_t s)
{
    const size_t n = s.n < size - 1 ? s.n : size - 1;
    if (n) {
        memcpy(out, s.p, n);
    }
    out[n] = 0;
    return n == s.n;
}

bool sip_str_uint(sip_str_t s, uint32_t *out)
{
    if (s.n == 0 || s.n > 10) {
        return false;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < s.n; i++) {
        if (!is_digit(s.p[i])) {
            return false;
        }
        v = v * 10 + (s.p[i] - '0');
    }
    if (v > UINT32_MAX) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

/* Cuts `s` at the first `c`: gives the part before it and leaves the part behind it. */
static sip_str_t cut(sip_str_t *s, char c)
{
    const char *at = s->n ? memchr(s->p, c, s->n) : NULL;
    sip_str_t head = *s;
    if (at) {
        head.n = at - s->p;
        s->p = at + 1;
        s->n -= head.n + 1;
    } else {
        s->p += s->n;
        s->n = 0;
    }
    return head;
}

bool sip_parse_ip4(sip_str_t s, uint8_t out[4])
{
    int dots = 0;
    for (size_t i = 0; i < s.n; i++) {
        dots += s.p[i] == '.';
    }
    if (dots != 3) {
        return false;
    }
    for (int i = 0; i < 4; i++) {
        uint32_t v;
        if (!sip_str_uint(cut(&s, '.'), &v) || v > 255) {
            return false;
        }
        out[i] = v;
    }
    return true;
}

/* ---- Reading messages -------------------------------------------------- */

static const struct {
    const char *name;
    char compact;
} COMPACT[] = {
    {"Via", 'v'}, {"From", 'f'}, {"To", 't'}, {"Call-ID", 'i'}, {"Contact", 'm'}, {"Content-Length", 'l'},
    {"Content-Type", 'c'}, {"Content-Encoding", 'e'}, {"Supported", 'k'}, {"Subject", 's'},
};

static bool name_matches(sip_str_t found, const char *name)
{
    if (sip_str_isi(found, name)) {
        return true;
    }
    if (found.n != 1) {
        return false;
    }
    for (size_t i = 0; i < sizeof(COMPACT) / sizeof(COMPACT[0]); i++) {
        if (COMPACT[i].compact == lower(found.p[0]) && strcmp(COMPACT[i].name, name) == 0) {
            return true;
        }
    }
    return false;
}

sip_str_t sip_header(const sip_msg_t *msg, const char *name, int index)
{
    for (int i = 0; i < msg->header_count; i++) {
        if (name_matches(msg->headers[i].name, name) && index-- == 0) {
            return msg->headers[i].value;
        }
    }
    return NONE;
}

/* The first position of one of `stops` outside "quotes" and <brackets>, or s.n. */
static size_t find_outside(sip_str_t s, const char *stops)
{
    bool quoted = false, angle = false;
    for (size_t i = 0; i < s.n; i++) {
        const char c = s.p[i];
        if (quoted) {
            if (c == '\\') {
                i++;
            } else if (c == '"') {
                quoted = false;
            }
        } else if (angle) {
            angle = c != '>';
        } else if (c && strchr(stops, c)) {
            return i;
        } else if (c == '"') {
            quoted = true;
        } else if (c == '<') {
            angle = true;
        }
    }
    return s.n;
}

bool sip_list_next(sip_str_t *rest, sip_str_t *item)
{
    while (rest->n) {
        const size_t at = find_outside(*rest, ",");
        *item = trim(slice(rest->p, at));
        const size_t used = at < rest->n ? at + 1 : at;
        rest->p += used;
        rest->n -= used;
        if (item->n) {
            return true;
        }
    }
    return false;
}

static sip_str_t unquote(sip_str_t s)
{
    s = trim(s);
    if (s.n >= 2 && s.p[0] == '"' && s.p[s.n - 1] == '"') {
        return slice(s.p + 1, s.n - 2);
    }
    return s;
}

bool sip_param(sip_str_t value, const char *name, sip_str_t *out)
{
    size_t at = find_outside(value, ";");
    while (at < value.n) {
        value = slice(value.p + at + 1, value.n - at - 1);
        at = find_outside(value, ";");
        sip_str_t v = slice(value.p, at);
        const sip_str_t key = trim(cut(&v, '='));
        if (sip_str_isi(key, name)) {
            *out = unquote(v);
            return true;
        }
    }
    return false;
}

static bool parse_start_line(sip_msg_t *msg, sip_str_t line)
{
    if (starts_with(line, "SIP/2.0 ")) {
        uint32_t code;
        if (line.n < 11 || !sip_str_uint(slice(line.p + 8, 3), &code) || code < 100 || code > 699 ||
            (line.n > 11 && line.p[11] != ' ')) {
            return false;
        }
        msg->status = code;
        return true;
    }
    msg->request = true;
    msg->method = cut(&line, ' ');
    msg->uri = cut(&line, ' ');
    return msg->method.n && msg->method.n < 16 && msg->uri.n && sip_str_isi(line, "SIP/2.0");
}

static bool parse_common(sip_msg_t *msg)
{
    sip_str_t vias = sip_header(msg, "Via", 0);
    msg->from = sip_header(msg, "From", 0);
    msg->to = sip_header(msg, "To", 0);
    msg->call_id = sip_header(msg, "Call-ID", 0);
    if (!msg->from.n || !msg->to.n || !msg->call_id.n || !sip_list_next(&vias, &msg->via)) {
        return false;
    }
    if (!sip_param(msg->via, "branch", &msg->branch)) {
        msg->branch = slice("", 0);
    }
    sip_str_t cseq = sip_header(msg, "CSeq", 0);
    if (!cseq.n || !sip_str_uint(cut(&cseq, ' '), &msg->cseq)) {
        return false;
    }
    msg->cseq_method = trim(cseq);
    return !msg->request || sip_str_is(msg->cseq_method, "ACK") || sip_str_is(msg->method, "ACK") ||
           (msg->cseq_method.n == msg->method.n && !memcmp(msg->cseq_method.p, msg->method.p, msg->method.n));
}

bool sip_parse(sip_msg_t *msg, char *buf, size_t len)
{
    memset(msg, 0, sizeof(*msg));
    if (len > SIP_MAX_MSG) {
        return false;
    }
    size_t start = 0, pos = 0;
    bool first = true;
    while (true) {
        const char *eol = pos < len ? memchr(buf + pos, '\n', len - pos) : NULL;
        if (!eol) {
            return false; /* the headers never ended */
        }
        const size_t nl = eol - buf;
        const size_t end = nl > start && buf[nl - 1] == '\r' ? nl - 1 : nl;
        if (end == start) {
            pos = nl + 1;
            break;
        }
        if (nl + 1 < len && is_space(buf[nl + 1])) {
            buf[nl] = ' '; /* a folded line: one long line instead */
            buf[end] = ' ';
            pos = nl + 1;
            continue;
        }
        sip_str_t line = slice(buf + start, end - start);
        if (memchr(line.p, 0, line.n) || memchr(line.p, '\r', line.n)) {
            return false;
        }
        if (first) {
            if (!parse_start_line(msg, line)) {
                return false;
            }
            first = false;
        } else {
            if (msg->header_count == SIP_MAX_HEADERS || !memchr(line.p, ':', line.n)) {
                return false;
            }
            sip_header_t *h = &msg->headers[msg->header_count++];
            h->name = trim(cut(&line, ':'));
            h->value = trim(line);
        }
        start = pos = nl + 1;
    }
    if (first || !parse_common(msg)) {
        return false;
    }
    msg->body = slice(buf + pos, len - pos);
    const sip_str_t length = sip_header(msg, "Content-Length", 0);
    if (length.p) {
        uint32_t n;
        if (!sip_str_uint(length, &n) || n > msg->body.n) {
            return false;
        }
        msg->body.n = n;
    }
    return true;
}

static bool parse_uri(sip_str_t uri, sip_addr_t *out)
{
    out->uri = uri;
    if (starts_with(uri, "tel:")) {
        sip_str_t rest = slice(uri.p + 4, uri.n - 4);
        out->user = cut(&rest, ';');
        return out->user.n > 0;
    }
    const size_t scheme = starts_with(uri, "sip:") ? 4 : starts_with(uri, "sips:") ? 5 : 0;
    if (!scheme) {
        return false;
    }
    sip_str_t rest = slice(uri.p + scheme, uri.n - scheme);
    if (memchr(rest.p, '@', rest.n)) {
        sip_str_t user = cut(&rest, '@');
        out->user = cut(&user, ':'); /* drop an old style password */
    }
    rest = cut(&rest, '?');
    rest = cut(&rest, ';');
    size_t colon = rest.n;
    if (rest.n && rest.p[0] == '[') {
        const char *close = memchr(rest.p, ']', rest.n);
        if (!close) {
            return false;
        }
        colon = close + 1 - rest.p;
    } else {
        const char *at = rest.n ? memchr(rest.p, ':', rest.n) : NULL;
        colon = at ? (size_t)(at - rest.p) : rest.n;
    }
    out->host = slice(rest.p, colon);
    if (colon < rest.n) {
        uint32_t port;
        if (rest.p[colon] != ':' || !sip_str_uint(slice(rest.p + colon + 1, rest.n - colon - 1), &port) ||
            port == 0 || port > 65535) {
            return false;
        }
        out->port = port;
    }
    return out->host.n > 0;
}

bool sip_addr_parse(sip_str_t value, sip_addr_t *out)
{
    memset(out, 0, sizeof(*out));
    value = trim(value);
    if (!value.n) {
        return false;
    }
    /* Find the '<' that is not inside a quoted display name. */
    size_t open = value.n;
    bool quoted = false;
    for (size_t i = 0; i < value.n; i++) {
        if (quoted && value.p[i] == '\\') {
            i++;
        } else if (value.p[i] == '"') {
            quoted = !quoted;
        } else if (!quoted && value.p[i] == '<') {
            open = i;
            break;
        }
    }
    if (open == value.n) {
        return parse_uri(trim(cut(&value, ';')), out);
    }
    out->display = unquote(slice(value.p, open));
    sip_str_t rest = slice(value.p + open + 1, value.n - open - 1);
    if (!memchr(rest.p, '>', rest.n)) {
        return false;
    }
    return parse_uri(trim(cut(&rest, '>')), out);
}

static int hex(char c)
{
    c = lower(c);
    return is_digit(c) ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* The length of the valid UTF-8 character at p, or 0. */
static size_t utf8_len(const char *p, size_t n)
{
    const uint8_t c = p[0];
    const size_t want = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
    if (!want || want > n) {
        return 0;
    }
    for (size_t i = 1; i < want; i++) {
        if ((p[i] & 0xC0) != 0x80) {
            return 0;
        }
    }
    return want;
}

void sip_addr_number(const sip_addr_t *addr, char *out, size_t size)
{
    char text[128];
    size_t n = 0;
    const sip_str_t s = addr->user;
    for (size_t i = 0; i < s.n && n < sizeof(text); i++) {
        char c = s.p[i];
        if (c == '%' && i + 2 < s.n && hex(s.p[i + 1]) >= 0 && hex(s.p[i + 2]) >= 0) {
            c = hex(s.p[i + 1]) * 16 + hex(s.p[i + 2]);
            i += 2;
        }
        text[n++] = c;
    }
    size_t used = 0;
    for (size_t i = 0; i < n;) {
        const size_t len = utf8_len(text + i, n - i);
        if (len == 0 || (uint8_t)text[i] < 32 || text[i] == 127) {
            i++; /* not text */
            continue;
        }
        if (used + len >= size) {
            break;
        }
        memcpy(out + used, text + i, len);
        used += len;
        i += len;
    }
    out[used] = 0;
    if (!used) {
        snprintf(out, size, "Unknown");
    }
}

/* ---- Writing messages -------------------------------------------------- */

void sip_buf_init(sip_buf_t *b, char *p, size_t cap)
{
    *b = (sip_buf_t){.p = p, .cap = cap};
    p[0] = 0;
}

void sip_put(sip_buf_t *b, const char *fmt, ...)
{
    if (b->overflow) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    const int n = vsnprintf(b->p + b->len, b->cap - b->len, fmt, args);
    va_end(args);
    if (n < 0 || (size_t)n >= b->cap - b->len) {
        b->overflow = true;
    } else {
        b->len += n;
    }
}

static void put_str(sip_buf_t *b, sip_str_t s)
{
    if (s.n) {
        sip_put(b, "%.*s", (int)s.n, s.p);
    }
}

void sip_put_request(sip_buf_t *b, const sip_request_t *r)
{
    sip_put(b, "%s %s SIP/2.0\r\n", r->method, r->uri);
    sip_put(b, "Via: SIP/2.0/UDP %s:%u;branch=%s;rport\r\n", r->ip, r->port, r->branch);
    sip_put(b, "Max-Forwards: 70\r\n%s", r->route);
    sip_put(b, "From: %s\r\nTo: %s\r\nCall-ID: %s\r\nCSeq: %u %s\r\n", r->from, r->to, r->call_id,
            (unsigned)r->cseq, r->method);
    sip_put(b, "User-Agent: esp-watch\r\n");
}

/* The top Via again, with the address and port the request really came from (RFC 3581). */
static void put_top_via(sip_buf_t *b, sip_str_t via, const char *src_ip, uint16_t src_port)
{
    size_t at = find_outside(via, ";");
    sip_put(b, "Via: ");
    put_str(b, trim(slice(via.p, at)));
    bool rport = false;
    while (at < via.n) {
        via = slice(via.p + at + 1, via.n - at - 1);
        at = find_outside(via, ";");
        const sip_str_t param = trim(slice(via.p, at));
        sip_str_t v = param;
        const sip_str_t key = trim(cut(&v, '='));
        if (sip_str_isi(key, "rport")) {
            rport = true;
        } else if (param.n && !sip_str_isi(key, "received")) {
            sip_put(b, ";");
            put_str(b, param);
        }
    }
    sip_put(b, ";received=%s", src_ip);
    if (rport) {
        sip_put(b, ";rport=%u", src_port);
    }
}

void sip_put_response(sip_buf_t *b, const sip_msg_t *req, int code, const char *reason, const char *to_tag,
                      const char *src_ip, uint16_t src_port)
{
    sip_put(b, "SIP/2.0 %d %s\r\n", code, reason);
    sip_str_t via;
    for (int i = 0; (via = sip_header(req, "Via", i)).p; i++) {
        if (i == 0) {
            sip_str_t top;
            sip_list_next(&via, &top);
            put_top_via(b, top, src_ip, src_port);
            sip_put(b, via.n ? "," : "");
        } else {
            sip_put(b, "Via: ");
        }
        put_str(b, via);
        sip_put(b, "\r\n");
    }
    sip_put(b, "From: ");
    put_str(b, req->from);
    sip_put(b, "\r\nTo: ");
    put_str(b, req->to);
    sip_str_t tag;
    if (to_tag && !sip_param(req->to, "tag", &tag)) {
        sip_put(b, ";tag=%s", to_tag);
    }
    sip_put(b, "\r\nCall-ID: ");
    put_str(b, req->call_id);
    sip_put(b, "\r\nCSeq: %u ", (unsigned)req->cseq);
    put_str(b, req->cseq_method);
    sip_put(b, "\r\n");
}

void sip_end(sip_buf_t *b, const char *sdp)
{
    if (sdp) {
        sip_put(b, "Content-Type: application/sdp\r\n");
    }
    sip_put(b, "Content-Length: %u\r\n\r\n%s", sdp ? (unsigned)strlen(sdp) : 0, sdp ? sdp : "");
}

bool sip_route_set(const sip_msg_t *msg, bool reversed, char *out, size_t size)
{
    sip_str_t entries[16];
    int n = 0;
    sip_str_t value;
    for (int i = 0; (value = sip_header(msg, "Record-Route", i)).p; i++) {
        sip_str_t item;
        while (sip_list_next(&value, &item)) {
            if (n == 16) {
                return false;
            }
            entries[n++] = item;
        }
    }
    sip_buf_t b;
    sip_buf_init(&b, out, size);
    for (int i = 0; i < n; i++) {
        sip_put(&b, i ? ", " : "Route: ");
        put_str(&b, entries[reversed ? n - 1 - i : i]);
    }
    sip_put(&b, n ? "\r\n" : "");
    if (b.overflow) {
        out[0] = 0;
    }
    return !b.overflow;
}

bool sip_escape_user(const char *user, char *out, size_t size)
{
    sip_buf_t b;
    sip_buf_init(&b, out, size);
    for (; *user; user++) {
        const char c = *user;
        const bool plain = is_digit(c) || (lower(c) >= 'a' && lower(c) <= 'z') || strchr("-_.!~*'()&=+$,;?/", c);
        sip_put(&b, plain ? "%c" : "%%%02X", (unsigned char)c);
    }
    return !b.overflow && b.len > 0;
}

/* ---- Digest login ------------------------------------------------------ */

static uint32_t rol(uint32_t v, int n)
{
    return v << n | v >> (32 - n);
}

static void md5_block(uint32_t state[4], const uint8_t *p)
{
    static const uint8_t shift[4][4] = {{7, 12, 17, 22}, {5, 9, 14, 20}, {4, 11, 16, 23}, {6, 10, 15, 21}};
    static const uint32_t k[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
    };
    uint32_t m[16];
    for (int i = 0; i < 16; i++) {
        m[i] = p[4 * i] | p[4 * i + 1] << 8 | p[4 * i + 2] << 16 | (uint32_t)p[4 * i + 3] << 24;
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        switch (i / 16) {
        case 0: f = (b & c) | (~b & d); g = i; break;
        case 1: f = (d & b) | (~d & c); g = (5 * i + 1) % 16; break;
        case 2: f = b ^ c ^ d; g = (3 * i + 5) % 16; break;
        default: f = c ^ (b | ~d); g = (7 * i) % 16; break;
        }
        const uint32_t next = b + rol(a + f + k[i] + m[g], shift[i / 16][i % 4]);
        a = d;
        d = c;
        c = b;
        b = next;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

typedef struct {
    uint32_t state[4];
    uint64_t total;
    uint8_t block[64];
} md5_t;

static void md5_start(md5_t *m)
{
    *m = (md5_t){.state = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476}};
}

static void md5_add(md5_t *m, const void *data, size_t len)
{
    const uint8_t *p = data;
    for (size_t i = 0; i < len; i++) {
        m->block[m->total++ % 64] = p[i];
        if (m->total % 64 == 0) {
            md5_block(m->state, m->block);
        }
    }
}

static void md5_finish(md5_t *m, uint8_t out[16])
{
    const uint64_t bits = m->total * 8;
    md5_add(m, "\x80", 1);
    while (m->total % 64 != 56) {
        md5_add(m, "", 1);
    }
    uint8_t length[8];
    for (int i = 0; i < 8; i++) {
        length[i] = bits >> (8 * i);
    }
    md5_add(m, length, 8);
    for (int i = 0; i < 16; i++) {
        out[i] = m->state[i / 4] >> (8 * (i % 4));
    }
}

void sip_md5(const void *data, size_t len, uint8_t out[16])
{
    md5_t m;
    md5_start(&m);
    md5_add(&m, data, len);
    md5_finish(&m, out);
}

/* MD5 of the parts joined with ':', as text. */
static void md5_join(char out[33], const char *const *parts, int count)
{
    md5_t m;
    md5_start(&m);
    for (int i = 0; i < count; i++) {
        if (i) {
            md5_add(&m, ":", 1);
        }
        md5_add(&m, parts[i], strlen(parts[i]));
    }
    uint8_t sum[16];
    md5_finish(&m, sum);
    for (int i = 0; i < 16; i++) {
        snprintf(out + 2 * i, 3, "%02x", sum[i]);
    }
}

void sip_digest(char out[33], const char *user, const char *realm, const char *password, const char *method,
                const char *uri, const char *nonce, uint32_t nc, const char *cnonce)
{
    char a1[33], a2[33], count[9];
    md5_join(a1, (const char *[]){user, realm, password}, 3);
    md5_join(a2, (const char *[]){method, uri}, 2);
    snprintf(count, sizeof(count), "%08x", (unsigned)nc);
    if (cnonce) {
        md5_join(out, (const char *[]){a1, nonce, count, cnonce, "auth", a2}, 6);
    } else {
        md5_join(out, (const char *[]){a1, nonce, a2}, 3);
    }
}

static bool parse_one_challenge(sip_str_t value, sip_challenge_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!starts_with(value, "Digest ")) {
        return false;
    }
    value = slice(value.p + 7, value.n - 7);
    bool fits = true, realm = false, auth = false, qop = false;
    sip_str_t item;
    while (sip_list_next(&value, &item)) {
        const sip_str_t key = trim(cut(&item, '='));
        sip_str_t v = unquote(item);
        if (sip_str_isi(key, "realm")) {
            realm = true;
            fits &= sip_str_copy(out->realm, sizeof(out->realm), v);
        } else if (sip_str_isi(key, "nonce")) {
            fits &= sip_str_copy(out->nonce, sizeof(out->nonce), v);
        } else if (sip_str_isi(key, "opaque")) {
            fits &= sip_str_copy(out->opaque, sizeof(out->opaque), v);
        } else if (sip_str_isi(key, "stale")) {
            out->stale = sip_str_isi(v, "true");
        } else if (sip_str_isi(key, "algorithm")) {
            fits &= sip_str_isi(v, "MD5");
        } else if (sip_str_isi(key, "qop")) {
            qop = true;
            sip_str_t option;
            while (sip_list_next(&v, &option)) {
                auth |= sip_str_isi(option, "auth");
            }
        }
    }
    out->qop_auth = auth;
    return fits && realm && out->nonce[0] && (auth || !qop);
}

bool sip_challenge_parse(const sip_msg_t *msg, sip_challenge_t *out)
{
    const bool proxy = msg->status == 407;
    sip_str_t value;
    /* A server may offer several algorithms, each in its own header. */
    for (int i = 0; (value = sip_header(msg, proxy ? "Proxy-Authenticate" : "WWW-Authenticate", i)).p; i++) {
        if (parse_one_challenge(value, out)) {
            out->proxy = proxy;
            return true;
        }
    }
    return false;
}

bool sip_put_auth(char *out, size_t size, const sip_challenge_t *c, const char *user, const char *password,
                  const char *method, const char *uri, uint32_t nc, const char *cnonce)
{
    char response[33];
    sip_digest(response, user, c->realm, password, method, uri, c->nonce, nc, c->qop_auth ? cnonce : NULL);
    sip_buf_t b;
    sip_buf_init(&b, out, size);
    sip_put(&b, "%s: Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", response=\"%s\", algorithm=MD5",
            c->proxy ? "Proxy-Authorization" : "Authorization", user, c->realm, c->nonce, uri, response);
    if (c->opaque[0]) {
        sip_put(&b, ", opaque=\"%s\"", c->opaque);
    }
    if (c->qop_auth) {
        sip_put(&b, ", qop=auth, nc=%08x, cnonce=\"%s\"", (unsigned)nc, cnonce);
    }
    sip_put(&b, "\r\n");
    return !b.overflow && !strpbrk(user, "\"\\\r\n");
}

/* ---- SDP --------------------------------------------------------------- */

static bool parse_connection(sip_str_t v, uint8_t ip[4])
{
    if (!starts_with(v, "IN IP4 ")) {
        return false;
    }
    v = slice(v.p + 7, v.n - 7);
    return sip_parse_ip4(trim(cut(&v, '/')), ip);
}

static bool parse_dir(sip_str_t v, sip_dir_t *dir)
{
    static const char *const names[] = {"sendrecv", "sendonly", "recvonly", "inactive"};
    for (int i = 0; i < 4; i++) {
        if (sip_str_is(v, names[i])) {
            *dir = (sip_dir_t)i;
            return true;
        }
    }
    return false;
}

#define MAX_FORMATS 32

bool sip_sdp_parse(sip_str_t body, sip_sdp_t *out)
{
    memset(out, 0, sizeof(*out));
    out->pcma_pt = out->pcmu_pt = out->dtmf_pt = out->audio_index = -1;
    uint8_t formats[MAX_FORMATS];
    int format_count = 0;
    bool have_ip = false, in_audio = false;
    int pcma_at = MAX_FORMATS, pcmu_at = MAX_FORMATS;

    while (body.n) {
        sip_str_t line = cut(&body, '\n');
        if (line.n && line.p[line.n - 1] == '\r') {
            line.n--;
        }
        if (line.n < 2 || line.p[1] != '=') {
            continue;
        }
        const char type = line.p[0];
        sip_str_t v = trim(slice(line.p + 2, line.n - 2));
        const bool session = out->media_count == 0;

        if (type == 'm') {
            if (out->media_count == SIP_SDP_MEDIA) {
                return false;
            }
            const int index = out->media_count++;
            const sip_str_t kind = cut(&v, ' ');
            sip_str_t ports = cut(&v, ' ');
            const sip_str_t proto = cut(&v, ' ');
            uint32_t port;
            sip_str_t list = v;
            if (!sip_str_copy(out->media[index].kind, sizeof(out->media[index].kind), kind) ||
                !sip_str_copy(out->media[index].proto, sizeof(out->media[index].proto), proto) ||
                !sip_str_copy(out->media[index].format, sizeof(out->media[index].format), cut(&list, ' ')) ||
                !sip_str_uint(cut(&ports, '/'), &port) || port > 65535) {
                return false;
            }
            in_audio = out->audio_index < 0 && sip_str_is(kind, "audio") && sip_str_is(proto, "RTP/AVP") && port;
            if (!in_audio) {
                continue;
            }
            out->audio_index = index;
            out->port = port;
            while (v.n && format_count < MAX_FORMATS) {
                uint32_t pt;
                const sip_str_t item = cut(&v, ' ');
                if (!sip_str_uint(item, &pt) || pt > 127) {
                    continue;
                }
                if (pt == 8) {
                    out->pcma_pt = 8;
                    pcma_at = format_count;
                } else if (pt == 0) {
                    out->pcmu_pt = 0;
                    pcmu_at = format_count;
                }
                formats[format_count++] = pt;
            }
        } else if (type == 'c' && (session || in_audio)) {
            if (!parse_connection(v, out->ip)) {
                return false;
            }
            have_ip = true;
        } else if (type == 'a' && (session || in_audio)) {
            if (parse_dir(v, &out->dir) || !in_audio) {
                continue;
            }
            uint32_t n;
            if (starts_with(v, "ptime:") && sip_str_uint(slice(v.p + 6, v.n - 6), &n) && n <= 200) {
                out->ptime = n;
            } else if (starts_with(v, "rtpmap:")) {
                v = slice(v.p + 7, v.n - 7);
                if (!sip_str_uint(cut(&v, ' '), &n)) {
                    continue;
                }
                int at = 0;
                while (at < format_count && formats[at] != n) {
                    at++;
                }
                v = trim(v);
                if (at == format_count) {
                    continue; /* describes something that is not on offer */
                }
                if (sip_str_isi(v, "telephone-event/8000")) {
                    out->dtmf_pt = n;
                } else if (n >= 96 && (sip_str_isi(v, "PCMA/8000") || sip_str_isi(v, "PCMA/8000/1")) && at < pcma_at) {
                    out->pcma_pt = n;
                    pcma_at = at;
                } else if (n >= 96 && (sip_str_isi(v, "PCMU/8000") || sip_str_isi(v, "PCMU/8000/1")) && at < pcmu_at) {
                    out->pcmu_pt = n;
                    pcmu_at = at;
                }
            }
        }
    }
    out->first = pcma_at < pcmu_at ? SIP_CODEC_PCMA : pcmu_at < MAX_FORMATS ? SIP_CODEC_PCMU : SIP_CODEC_NONE;
    return have_ip && out->audio_index >= 0;
}

sip_codec_t sip_sdp_choose(const sip_sdp_t *sdp, bool is_answer, int *pt)
{
    sip_codec_t codec = sdp->first;
    if (!is_answer && sdp->pcma_pt >= 0) {
        codec = SIP_CODEC_PCMA;
    }
    if (pt) {
        *pt = codec == SIP_CODEC_PCMA ? sdp->pcma_pt : sdp->pcmu_pt;
    }
    return codec;
}

bool sip_sdp_build(char *out, size_t size, const char *ip, uint16_t port, uint32_t session, uint32_t version,
                   const sip_sdp_t *offer)
{
    sip_buf_t b;
    sip_buf_init(&b, out, size);
    sip_put(&b, "v=0\r\no=watch %u %u IN IP4 %s\r\ns=call\r\nc=IN IP4 %s\r\nt=0 0\r\n", (unsigned)session,
            (unsigned)version, ip, ip);
    if (!offer) {
        sip_put(&b, "m=audio %u RTP/AVP 8 0 %d\r\na=rtpmap:8 PCMA/8000\r\na=rtpmap:0 PCMU/8000\r\n", port, SIP_DTMF_PT);
        sip_put(&b, "a=rtpmap:%d telephone-event/8000\r\na=fmtp:%d 0-15\r\n", SIP_DTMF_PT, SIP_DTMF_PT);
        sip_put(&b, "a=ptime:20\r\na=sendrecv\r\n");
        return !b.overflow;
    }
    int pt;
    const sip_codec_t codec = sip_sdp_choose(offer, false, &pt);
    if (codec == SIP_CODEC_NONE) {
        return false;
    }
    for (int i = 0; i < offer->media_count; i++) {
        if (i != offer->audio_index) {
            /* Port 0: we do not take part in this one. */
            sip_put(&b, "m=%s 0 %s %s\r\n", offer->media[i].kind, offer->media[i].proto, offer->media[i].format);
            continue;
        }
        sip_put(&b, "m=audio %u RTP/AVP %d", port, pt);
        if (offer->dtmf_pt >= 0) {
            sip_put(&b, " %d", offer->dtmf_pt);
        }
        sip_put(&b, "\r\na=rtpmap:%d %s/8000\r\n", pt, codec == SIP_CODEC_PCMA ? "PCMA" : "PCMU");
        if (offer->dtmf_pt >= 0) {
            sip_put(&b, "a=rtpmap:%d telephone-event/8000\r\na=fmtp:%d 0-15\r\n", offer->dtmf_pt, offer->dtmf_pt);
        }
        static const char *const mirrored[] = {"sendrecv", "recvonly", "sendonly", "inactive"};
        sip_put(&b, "a=ptime:20\r\na=%s\r\n", mirrored[offer->dir]);
    }
    return !b.overflow;
}

/* ---- G.711 ------------------------------------------------------------- */

uint8_t sip_alaw_encode(int16_t pcm)
{
    int v = pcm >> 3; /* 13 bits */
    uint8_t mask = 0xD5;
    if (v < 0) {
        mask = 0x55;
        v = -v - 1;
    }
    int segment = 0;
    while (segment < 7 && v > (0x1F << segment | ((1 << segment) - 1))) {
        segment++;
    }
    const int step = segment < 2 ? 1 : segment;
    return (uint8_t)(segment << 4 | ((v >> step) & 0x0F)) ^ mask;
}

int16_t sip_alaw_decode(uint8_t v)
{
    v ^= 0x55;
    const int segment = (v & 0x70) >> 4;
    int t = (v & 0x0F) << 4;
    t += segment ? 0x108 : 8;
    if (segment > 1) {
        t <<= segment - 1;
    }
    return v & 0x80 ? t : -t;
}

uint8_t sip_ulaw_encode(int16_t pcm)
{
    int v = pcm;
    const int sign = v < 0 ? 0x80 : 0;
    if (sign) {
        v = -v;
    }
    if (v > 32635) {
        v = 32635;
    }
    v += 0x84;
    int segment = 7;
    while (segment > 0 && !(v & (0x80 << segment))) {
        segment--;
    }
    return ~(sign | segment << 4 | ((v >> (segment + 3)) & 0x0F));
}

int16_t sip_ulaw_decode(uint8_t v)
{
    v = ~v;
    const int t = ((((v & 0x0F) << 3) + 0x84) << ((v & 0x70) >> 4)) - 0x84;
    return v & 0x80 ? -t : t;
}

/* ---- RTP --------------------------------------------------------------- */

void sip_rtp_pack(const sip_rtp_t *h, uint8_t out[SIP_RTP_HEADER])
{
    out[0] = 0x80; /* version 2 */
    out[1] = (h->marker ? 0x80 : 0) | (h->pt & 0x7F);
    out[2] = h->seq >> 8;
    out[3] = h->seq;
    for (int i = 0; i < 4; i++) {
        out[4 + i] = h->ts >> (24 - 8 * i);
        out[8 + i] = h->ssrc >> (24 - 8 * i);
    }
}

bool sip_rtp_parse(sip_rtp_t *h, const uint8_t *data, size_t len)
{
    if (len < SIP_RTP_HEADER || data[0] >> 6 != 2) {
        return false;
    }
    h->marker = data[1] & 0x80;
    h->pt = data[1] & 0x7F;
    h->seq = data[2] << 8 | data[3];
    h->ts = (uint32_t)data[4] << 24 | data[5] << 16 | data[6] << 8 | data[7];
    h->ssrc = (uint32_t)data[8] << 24 | data[9] << 16 | data[10] << 8 | data[11];
    size_t at = SIP_RTP_HEADER + 4 * (data[0] & 0x0F); /* contributing sources */
    if (data[0] & 0x10) {                              /* a header extension */
        if (len < at + 4) {
            return false;
        }
        at += 4 + 4 * (size_t)(data[at + 2] << 8 | data[at + 3]);
    }
    if (data[0] & 0x20) { /* padding: the last byte says how much */
        const size_t pad = data[len - 1];
        if (pad == 0 || pad > len) {
            return false;
        }
        len -= pad;
    }
    if (at > len) {
        return false;
    }
    h->payload = data + at;
    h->payload_len = len - at;
    return true;
}

bool sip_dtmf_pack(char digit, bool end, uint16_t duration, uint8_t out[4])
{
    static const char digits[] = "0123456789*#ABCD";
    const char *at = digit ? strchr(digits, digit) : NULL;
    if (!at) {
        return false;
    }
    out[0] = at - digits;
    out[1] = (end ? 0x80 : 0) | 10; /* -10 dBm */
    out[2] = duration >> 8;
    out[3] = duration;
    return true;
}

/* ---- Jitter buffer ----------------------------------------------------- */

void sip_jb_init(sip_jb_t *jb, int target_ms, int max_ms)
{
    memset(jb, 0, sizeof(*jb));
    jb->target = target_ms * 8;
    jb->max = max_ms * 8;
}

void sip_jb_count(sip_jb_t *jb, uint16_t seq)
{
    jb->received++;
    const int16_t ahead = seq - jb->max_seq;
    if (!jb->seq_started || ahead > 1000 || ahead < -100) {
        jb->seq_started = true; /* the first packet, or the sender started over */
        jb->max_seq = seq;
    } else if (ahead > 0) {
        jb->lost += ahead - 1;
        jb->max_seq = seq;
    } else if (ahead < 0 && jb->lost) {
        jb->lost--; /* it was only overtaken */
    }
}

static void jb_restart(sip_jb_t *jb, uint32_t ssrc, uint32_t ts)
{
    if (jb->started) {
        jb->resyncs++;
    }
    memset(jb->valid, 0, sizeof(jb->valid));
    jb->started = true;
    jb->ssrc = ssrc;
    jb->play_ts = ts - jb->target;
    jb->newest_ts = ts;
    jb->late_score = 0;
}

void sip_jb_put(sip_jb_t *jb, uint32_t ssrc, uint32_t ts, const int16_t *pcm, size_t n)
{
    if (n == 0 || n > SIP_JB_RING / 4) {
        return;
    }
    if (!jb->started || ssrc != jb->ssrc) {
        jb_restart(jb, ssrc, ts);
    }
    int32_t ahead = ts - jb->play_ts;
    if (ahead + (int32_t)n <= 0) {
        jb->late++;
        jb->late_score += 8;
        if (jb->late_score < SIP_JB_LATE_RESYNC && ahead > -SIP_JB_RING) {
            return;
        }
        jb_restart(jb, ssrc, ts);
    } else if (ahead > SIP_JB_RING - (int32_t)n) {
        jb_restart(jb, ssrc, ts);
    } else if (jb->late_score > 0) {
        jb->late_score--;
    }
    ahead = ts - jb->play_ts;
    for (size_t i = ahead < 0 ? -ahead : 0; i < n; i++) {
        const uint32_t at = (ts + i) % SIP_JB_RING;
        jb->pcm[at] = pcm[i];
        jb->valid[at] = 1;
    }
    if ((int32_t)(ts + n - jb->newest_ts) > 0) {
        jb->newest_ts = ts + n;
    }
    /* Too much waiting (their clock is faster, or the network caught up): skip to the wanted delay. */
    if ((int32_t)(jb->newest_ts - jb->play_ts) > jb->max) {
        while ((int32_t)(jb->newest_ts - jb->play_ts) > jb->target) {
            jb->valid[jb->play_ts++ % SIP_JB_RING] = 0;
        }
        jb->resyncs++;
    }
}

void sip_jb_get(sip_jb_t *jb, int16_t out[SIP_FRAME])
{
    if (!jb->started) {
        memset(out, 0, SIP_FRAME * sizeof(out[0]));
        return;
    }
    const int fade = jb->conceal_run < 3 ? 192 - 64 * jb->conceal_run : 0; /* 3/4, 1/2, 1/4, silence */
    int missing = 0;
    for (int i = 0; i < SIP_FRAME; i++) {
        const uint32_t at = (jb->play_ts + i) % SIP_JB_RING;
        if (jb->valid[at]) {
            jb->valid[at] = 0;
            out[i] = jb->pcm[at];
        } else {
            out[i] = jb->last[i] * fade / 256;
            missing++;
        }
    }
    jb->play_ts += SIP_FRAME;
    if (missing) {
        jb->conceal_run++;
        jb->concealed++;
    } else {
        jb->conceal_run = 0;
        memcpy(jb->last, out, sizeof(jb->last));
    }
}

int sip_jb_depth_ms(const sip_jb_t *jb)
{
    const int32_t samples = jb->newest_ts - jb->play_ts;
    return jb->started && samples > 0 ? samples / 8 : 0;
}

/* ---- 16 kHz <-> 8 kHz -------------------------------------------------- */

/*
 * A half-band low-pass of 31 taps (Kaiser window): flat to 3.4 kHz, -37 dB at 4.6 kHz, -77 dB at 6 kHz.
 * Every second tap is zero and the middle one is one half; these are the others, going outwards.
 */
static const int16_t FIR[8] = {10389, -3279, 1759, -1056, 641, -374, 199, -87};

static int16_t clamp16(int32_t v)
{
    return v > 32767 ? 32767 : v < -32768 ? -32768 : v;
}

void sip_down2(sip_resampler_t *r, const int16_t *in, int16_t *out, size_t out_n)
{
    enum { PAST = SIP_FIR_TAPS - 1 };
    int16_t x[PAST + 2 * SIP_RESAMPLE_MAX];
    if (out_n > SIP_RESAMPLE_MAX) {
        return;
    }
    memcpy(x, r->hist, sizeof(r->hist));
    memcpy(x + PAST, in, 2 * out_n * sizeof(x[0]));
    for (size_t n = 0; n < out_n; n++) {
        const int16_t *mid = x + 2 * n + PAST / 2;
        int64_t sum = 16384 * (int64_t)mid[0] + 16384;
        for (int j = 0; j < 8; j++) {
            sum += (int64_t)FIR[j] * (mid[2 * j + 1] + mid[-2 * j - 1]);
        }
        out[n] = clamp16((int32_t)(sum >> 15));
    }
    memcpy(r->hist, x + 2 * out_n, sizeof(r->hist));
}

void sip_up2(sip_resampler_t *r, const int16_t *in, size_t in_n, int16_t *out)
{
    enum { PAST = SIP_FIR_TAPS / 2 };
    int16_t x[PAST + SIP_RESAMPLE_MAX];
    if (in_n > SIP_RESAMPLE_MAX) {
        return;
    }
    memcpy(x, r->hist, PAST * sizeof(x[0]));
    memcpy(x + PAST, in, in_n * sizeof(x[0]));
    for (size_t n = 0; n < in_n; n++) {
        const int16_t *mid = x + PAST + n - 7;
        int64_t sum = 8192;
        for (int j = 0; j < 8; j++) {
            sum += (int64_t)FIR[j] * (mid[j] + mid[-j - 1]);
        }
        out[2 * n] = clamp16((int32_t)(sum >> 14));
        out[2 * n + 1] = mid[0];
    }
    memcpy(r->hist, x + in_n, PAST * sizeof(x[0]));
}
