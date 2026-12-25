#!/usr/bin/env python3
"""A test partner for the watch's SIP phone: a tiny registrar plus an automatic call partner.

  sip_peer.py                          wait for the watch to register and call; echo its audio back
  sip_peer.py --media tone             send a 440 Hz tone (one second on, one second off) instead
  sip_peer.py --call-after 3           call the watch three seconds after it registers
  sip_peer.py --record mic.wav         save what the watch's microphone sent
  sip_peer.py --selftest               check this tool against a scripted client on localhost

On the watch set: server = this computer's address and port (printed at the start), user "watch",
password "watch1234" (change them with --user and --password).

The number the watch dials picks what happens:
  7...   answer, then hang up after 5 seconds
  8...   ring forever, to test cancelling
  9...   reject with 486 Busy Here
  other  answer after --answer-after seconds and run the --media mode

Commands while it runs: call, hangup, status, quit.

SIP over UDP and IPv4 with G.711 audio, one call at a time. It is a development tool for a trusted network:
calls are not authenticated, only the registration is. Needs only the Python 3 standard library.
"""
import argparse
import hashlib
import heapq
import hmac
import itertools
import math
import os
import queue
import random
import re
import secrets
import select
import socket
import struct
import sys
import tempfile
import threading
import time
import traceback
import wave

RATE = 8000
FRAME = 160  # samples in 20 ms
FRAME_TIME = 0.02
ECHO_DELAY = RATE  # samples: one second
STATS_INTERVAL = 5.0

T1 = 0.5  # RFC 3261: first retransmission interval over UDP
T2 = 4.0  # the longest interval
GIVE_UP = 64 * T1
RING_LIMIT = 180.0  # how long an outgoing call rings before it is cancelled

PCMU, PCMA = 0, 8
CODEC_NAMES = {PCMA: "PCMA", PCMU: "PCMU"}
EVENT_PT = 101  # the payload type offered for telephone-event
DIGITS = "0123456789*#ABCD"

ALLOW = ("Allow", "INVITE, ACK, CANCEL, BYE, OPTIONS, REGISTER")
COMPACT = {"v": "via", "f": "from", "t": "to", "i": "call-id", "m": "contact", "l": "content-length",
           "c": "content-type", "s": "subject", "k": "supported", "e": "content-encoding"}


# ---- G.711 ----

def alaw_encode(sample):
    value, mask = sample >> 3, 0xD5
    if value < 0:
        value, mask = -value - 1, 0x55
    segment = max(0, value.bit_length() - 5)
    return ((segment << 4) | ((value >> max(1, segment)) & 0x0F)) ^ mask


def alaw_decode(code):
    code ^= 0x55
    segment = (code >> 4) & 7
    value = ((code & 0x0F) << 4) + (0x108 if segment else 8)
    value <<= max(0, segment - 1)
    return value if code & 0x80 else -value


def ulaw_encode(sample):
    value = min(abs(sample), 32635) + 0x84
    segment = value.bit_length() - 8
    return ~((0x80 if sample < 0 else 0) | (segment << 4) | ((value >> (segment + 3)) & 0x0F)) & 0xFF


def ulaw_decode(code):
    code = ~code & 0xFF
    value = ((((code & 0x0F) << 3) + 0x84) << ((code >> 4) & 7)) - 0x84
    return -value if code & 0x80 else value


# The encode tables are indexed by the sample as an unsigned 16-bit number.
SIGNED = [i if i < 32768 else i - 65536 for i in range(65536)]
ENCODE = {PCMA: bytes(map(alaw_encode, SIGNED)), PCMU: bytes(map(ulaw_encode, SIGNED))}
DECODE = {PCMA: [alaw_decode(i) for i in range(256)], PCMU: [ulaw_decode(i) for i in range(256)]}


def encode(codec, samples):
    table = ENCODE[codec]
    return bytes([table[s & 0xFFFF] for s in samples])


def decode(codec, payload):
    table = DECODE[codec]
    return [table[b] for b in payload]


def sine(frequency, seconds, amplitude=8000):
    return [round(amplitude * math.sin(2 * math.pi * frequency * i / RATE)) for i in range(round(RATE * seconds))]


# ---- SIP and SDP text ----

class SipMessage:
    """One parsed request or response. Header names are stored in lower case and in their long form."""

    def __init__(self, data):
        head, separator, body = data.partition(b"\r\n\r\n")
        if not separator:
            raise ValueError("no empty line after the headers (are the line ends CRLF?)")
        lines = re.sub(r"\r\n[ \t]+", " ", head.decode("utf-8", "replace").lstrip("\r\n")).split("\r\n")
        self.start = lines[0]
        self.headers = []
        for line in lines[1:]:
            name, colon, value = line.partition(":")
            if not colon:
                raise ValueError(f"bad header line {line!r}")
            name = name.strip().lower()
            self.headers.append((COMPACT.get(name, name), value.strip()))

        length = self.get("content-length")
        if length and not length.isdigit():
            raise ValueError(f"bad Content-Length {length!r}")
        if length and int(length) > len(body):
            raise ValueError(f"Content-Length says {length}, but the body has {len(body)} bytes")
        self.body = body[:int(length)] if length else body

        self.method = self.uri = self.status = None
        self.reason = ""
        parts = self.start.split(" ", 2)
        if parts[0] == "SIP/2.0" and len(parts) >= 2 and parts[1].isdigit():
            self.status = int(parts[1])
            self.reason = parts[2] if len(parts) == 3 else ""
        elif len(parts) == 3 and parts[2] == "SIP/2.0":
            self.method, self.uri = parts[0], parts[1]
        else:
            raise ValueError(f"bad first line {self.start!r}")

        for name in ("via", "from", "to", "call-id", "cseq"):
            if not self.get(name):
                raise ValueError(f"no {name} header")
        match = re.fullmatch(r"(\d+)\s+(\S+)", self.get("cseq"))
        if not match:
            raise ValueError(f"bad CSeq {self.get('cseq')!r}")
        self.cseq, self.cseq_method = int(match[1]), match[2]
        if self.method and self.method != self.cseq_method:
            raise ValueError(f"CSeq names {self.cseq_method} in a {self.method} request")
        self.call_id = self.get("call-id")

    def get(self, name, default=""):
        return next((value for key, value in self.headers if key == name), default)

    def all(self, name):
        """Every value of a header that may be repeated or comma-separated."""
        return [part for key, value in self.headers if key == name for part in split_commas(value)]


def split_commas(value):
    """Split at commas, but not inside quotes or angle brackets."""
    return [part.strip() for part in re.findall(r'(?:"(?:\\.|[^"\\])*"|<[^>]*>|[^,"<])+', value) if part.strip()]


def parse_params(text):
    params = {}
    for part in text.split(";"):
        name, _, value = part.partition("=")
        if name.strip():
            params[name.strip().lower()] = value.strip()
    return params


def parse_address(value):
    """Split a From, To or Contact value into its URI and its header parameters."""
    match = re.match(r'\s*(?:"(?:\\.|[^"\\])*"|[^<"]*)\s*<([^>]*)>(.*)', value)
    if match:
        return match[1], parse_params(match[2])
    uri, _, params = value.partition(";")
    return uri.strip(), parse_params(params)


def tag_of(value):
    return parse_address(value)[1].get("tag", "")


def uri_user(uri):
    match = re.match(r"(?:sips?:([^@;?]*)@|tel:([^;?]*))", uri, re.I)
    return (match[1] or match[2] or "") if match else ""


def parse_via(value):
    """Return host, port and parameters of one Via value."""
    match = re.match(r"SIP\s*/\s*2\.0\s*/\s*\w+\s+([^;:\s]+)\s*(?::\s*(\d+))?\s*(.*)", value, re.I)
    if not match:
        raise ValueError(f"bad Via {value!r}")
    return match[1], int(match[2] or 5060), parse_params(match[3])


def build_message(start, headers, body=b""):
    lines = [start] + [f"{name}: {value}" for name, value in headers]
    if body:
        lines.append("Content-Type: application/sdp")
    lines.append(f"Content-Length: {len(body)}")
    return "\r\n".join(lines).encode() + b"\r\n\r\n" + body


def digest_response(user, realm, password, method, uri, nonce, qop="", nc="", cnonce=""):
    """The MD5 digest of RFC 2617, with qop="auth" or in the older form without qop."""
    def md5(text):
        return hashlib.md5(text.encode()).hexdigest()

    middle = f"{nonce}:{nc}:{cnonce}:{qop}" if qop else nonce
    return md5(f"{md5(f'{user}:{realm}:{password}')}:{middle}:{md5(f'{method}:{uri}')}")


def parse_digest(value):
    scheme, _, rest = value.partition(" ")
    if scheme.lower() != "digest":
        return {}
    pairs = re.findall(r'(\w+)\s*=\s*(?:"((?:\\.|[^"\\])*)"|([^\s,]*))', rest)
    return {name.lower(): quoted or plain for name, quoted, plain in pairs}


class Sdp:
    """What matters here of a session description: where to send audio, and in which formats."""

    def __init__(self, body):
        self.host, self.port, self.codecs, self.event_pt, self.media = "", 0, [], None, []
        formats, section = [], "session"
        for line in body.decode("utf-8", "replace").splitlines():
            kind, _, value = line.strip().partition("=")
            if kind == "m":
                self.media.append(value)
                fields = value.split()
                section = "other"
                if len(fields) >= 4 and fields[0] == "audio" and fields[2] == "RTP/AVP" and not formats:
                    section = "audio"
                    port = fields[1].split("/")[0]
                    self.port = int(port) if port.isdigit() and int(port) < 65536 else 0
                    formats = [int(f) for f in fields[3:] if f.isdigit()]
            elif kind == "c" and section != "other":
                self.host = value.rpartition(" ")[2].split("/")[0]
            elif kind == "a" and section == "audio":
                match = re.match(r"rtpmap:\s*(\d+)\s+telephone-event/8000", value, re.I)
                if match and int(match[1]) in formats:
                    self.event_pt = int(match[1])
        self.codecs = [f for f in formats if f in CODEC_NAMES]


def build_sdp(ip, port, codecs, event_pt, offer=None):
    """Our session description. An answer must have as many media lines as the offer; extra ones get port 0."""
    formats = [str(c) for c in codecs] + ([str(event_pt)] if event_pt is not None else [])
    audio = [f"m=audio {port} RTP/AVP {' '.join(formats)}"]
    audio += [f"a=rtpmap:{c} {CODEC_NAMES[c]}/8000" for c in codecs]
    if event_pt is not None:
        audio += [f"a=rtpmap:{event_pt} telephone-event/8000", f"a=fmtp:{event_pt} 0-15"]
    audio += ["a=ptime:20", "a=sendrecv"]

    number = random.randrange(1, 2 ** 31)
    lines = ["v=0", f"o=- {number} {number} IN IP4 {ip}", "s=sip-peer", f"c=IN IP4 {ip}", "t=0 0"]
    placed = False
    for media in offer.media if offer else ["audio"]:
        if media.startswith("audio") and not placed and (not offer or "RTP/AVP " in media):
            lines += audio
            placed = True
        else:
            fields = media.split()
            lines.append(" ".join(["m=" + fields[0], "0"] + fields[2:]))
    return "\r\n".join(lines).encode() + b"\r\n"


# ---- Audio of one call ----

class Media:
    """Sends a frame every 20 ms and takes in whatever arrives, for as long as the call is up."""

    def __init__(self, peer, sdp, codecs, signalling_ip):
        self.peer, self.log, self.mode = peer, peer.log, peer.args.media
        self.sdp_address = self.address = None
        self.codec, self.event_pt = PCMA, None
        self.set_remote(sdp, codecs, signalling_ip)

        self.sequence, self.timestamp = random.randrange(65536), random.randrange(2 ** 32)
        self.ssrc = random.randrange(2 ** 32)
        self.sent = 0
        self.position = 0  # samples played so far; the echo buffer is a ring around it
        self.echo = [0] * (4 * RATE)
        self.echo_base = None  # (their timestamp, our position) that belong together
        self.tone = sine(440, 1.0) + [0] * RATE

        self.received = self.reported = self.lost = self.late = 0
        self.their_ssrc = self.last_sequence = None
        self.transit, self.jitter, self.peak = None, 0.0, 0
        self.event_seen = self.event_ended = None
        self.noted = set()

        self.wav, self.wav_next = None, None
        if peer.args.record:
            self.open_recording(peer.args.record)

        self.next_send = time.monotonic()
        self.timers = [peer.after(0, self.tick), peer.after(STATS_INTERVAL, self.report)]

    def set_remote(self, sdp, codecs, signalling_ip):
        """Take the address and codec from their SDP; without one (it may come with the ACK) wait for RTP."""
        if not sdp:
            return
        host = sdp.host
        try:
            socket.inet_aton(host)
        except OSError:
            self.log(f"their SDP has no usable IPv4 address ({host!r}); using {signalling_ip}")
            host = signalling_ip
        if codecs:
            self.codec = codecs[0]
        self.event_pt = sdp.event_pt
        if sdp.port and host != "0.0.0.0":
            self.sdp_address = self.address = (host, sdp.port)
        self.log(f"audio: {CODEC_NAMES[self.codec]} to {host}:{sdp.port}, mode {self.mode}, "
                 f"telephone-event {self.event_pt if self.event_pt is not None else 'not offered'}")

    def open_recording(self, path):
        """Each call gets a file of its own: FILE.wav, FILE-2.wav, ..."""
        self.peer.recordings += 1
        if self.peer.recordings > 1:
            base, extension = os.path.splitext(path)
            path = f"{base}-{self.peer.recordings}{extension}"
        try:
            self.wav = wave.open(path, "wb")
        except OSError as error:
            self.log(f"cannot record: {error}")
            return
        self.wav.setnchannels(1)
        self.wav.setsampwidth(2)
        self.wav.setframerate(RATE)
        self.log(f"recording to {path}")

    def close(self):
        for timer in self.timers:
            timer.cancel()
        self.report(again=False)
        if self.wav:
            self.wav.close()

    def note(self, text):
        """Log something that would otherwise repeat with every packet."""
        if text not in self.noted:
            self.noted.add(text)
            self.log(text)

    # Sending

    def next_frame(self):
        frame = [0] * FRAME
        if self.mode in ("echo", "both"):
            start = self.position % len(self.echo)
            frame = self.echo[start:start + FRAME]
            self.echo[start:start + FRAME] = [0] * FRAME
        if self.mode in ("tone", "both"):
            start = self.position % len(self.tone)
            frame = [max(-32768, min(32767, a + b)) for a, b in zip(frame, self.tone[start:start + FRAME])]
        self.position += FRAME
        return frame

    def tick(self):
        now = time.monotonic()
        if now - self.next_send > 0.5:  # the computer was asleep or stopped: do not send a burst
            self.log(f"sending fell {now - self.next_send:.1f} s behind; carrying on from here")
            self.next_send = now
        while self.next_send <= now:
            payload = encode(self.codec, self.next_frame())
            if self.address:
                marker = 0x80 if self.sent == 0 else 0
                header = struct.pack(">BBHII", 0x80, marker | self.codec, self.sequence, self.timestamp, self.ssrc)
                self.peer.send_rtp(header + payload, self.address)
                self.sent += 1
                self.sequence = (self.sequence + 1) & 0xFFFF
            self.timestamp = (self.timestamp + FRAME) & 0xFFFFFFFF
            self.next_send += FRAME_TIME
        self.timers[0] = self.peer.at(self.next_send, self.tick)

    # Receiving

    def receive(self, data, address):
        if len(data) < 12 or data[0] >> 6 != 2:
            self.note(f"ignoring packets that are not RTP from {address[0]}:{address[1]}")
            return
        first, second, sequence, timestamp, ssrc = struct.unpack_from(">BBHII", data)
        start = 12 + 4 * (first & 0x0F)
        if first & 0x10 and len(data) >= start + 4:  # header extension
            start += 4 + 4 * struct.unpack_from(">H", data, start + 2)[0]
        end = len(data) - (data[-1] if first & 0x20 else 0)
        payload, payload_type = data[start:end], second & 0x7F

        if address != self.address:
            if address != self.sdp_address:
                self.log(f"RTP arrives from {address[0]}:{address[1]}, not the SDP address; sending there")
            self.address = address
        if ssrc != self.their_ssrc:
            if self.their_ssrc is not None:
                self.log("their SSRC changed; starting over with the sequence numbers")
            self.their_ssrc, self.last_sequence, self.transit, self.echo_base = ssrc, None, None, None
        self.received += 1
        if not self.count_sequence(sequence):
            return

        if payload_type == self.event_pt:
            self.on_event(payload, timestamp)
        elif payload_type in DECODE:
            self.on_audio(payload_type, payload, timestamp)
        else:
            self.note(f"ignoring RTP payload type {payload_type}")

    def count_sequence(self, sequence):
        """Keep the loss count; False for a packet that was seen already."""
        step = 1 if self.last_sequence is None else (sequence - self.last_sequence) & 0xFFFF
        if step == 0:
            self.late += 1
            return False
        if step >= 0x8000:  # older than the newest: it was counted as lost when it was skipped
            self.late += 1
            self.lost = max(0, self.lost - 1)
            return True
        self.lost += step - 1
        self.last_sequence = sequence
        return True

    def on_audio(self, codec, payload, timestamp):
        # Interarrival jitter as in RFC 3550, in timestamp units.
        transit = (round(time.monotonic() * RATE) - timestamp) & 0xFFFFFFFF
        if self.transit is not None:
            change = (transit - self.transit) & 0xFFFFFFFF
            self.jitter += (min(change, 2 ** 32 - change) - self.jitter) / 16
        self.transit = transit

        if len(payload) != FRAME:
            self.note(f"their packets hold {len(payload)} samples, not {FRAME}")
        samples = decode(codec, payload)
        self.peak = max(self.peak, max(map(abs, samples), default=0))
        self.store_echo(samples, timestamp)
        if self.wav:
            self.record(samples, timestamp)

    def store_echo(self, samples, timestamp):
        """Place the samples by their timestamp, so that jitter and loss do not shift the echo."""
        where = -1
        if self.echo_base:
            where = self.echo_base[1] + signed32(timestamp - self.echo_base[0])
        if not self.position <= where <= self.position + 2 * ECHO_DELAY:
            where = self.position + ECHO_DELAY
            self.echo_base = (timestamp, where)
        for i, sample in enumerate(samples):
            self.echo[(where + i) % len(self.echo)] = sample

    def record(self, samples, timestamp):
        """Write in timestamp order; short gaps become silence, packets that come too late are left out."""
        gap = signed32(timestamp - self.wav_next) if self.wav_next is not None else 0
        if -RATE < gap < 0:
            return
        if 0 < gap < 10 * RATE:
            self.wav.writeframes(bytes(2 * gap))
        self.wav.writeframes(struct.pack(f"<{len(samples)}h", *samples))
        self.wav_next = (timestamp + len(samples)) & 0xFFFFFFFF

    def on_event(self, payload, timestamp):
        """All packets of one key press share a timestamp; the end is sent three times."""
        if len(payload) < 4:
            return
        event, flags, duration = struct.unpack_from(">BBH", payload)
        digit = DIGITS[event] if event < len(DIGITS) else f"event {event}"
        if timestamp != self.event_seen:
            self.event_seen = timestamp
            self.peer.digits += digit
            self.log(f"telephone-event: digit {digit}")
        if flags & 0x80 and timestamp != self.event_ended:
            self.event_ended = timestamp
            self.log(f"telephone-event: digit {digit} ended after {duration * 1000 // RATE} ms")

    def report(self, again=True):
        level = f"{20 * math.log10(self.peak / 32768):.0f} dBFS" if self.peak else "silent"
        self.log(f"RTP in {self.received} (+{self.received - self.reported}), lost {self.lost}, "
                 f"late or repeated {self.late}, jitter {self.jitter * 1000 / RATE:.1f} ms, peak {level}; "
                 f"out {self.sent}")
        self.reported, self.peak = self.received, 0
        if again:
            self.timers[1] = self.peer.after(STATS_INTERVAL, self.report)


def signed32(value):
    value &= 0xFFFFFFFF
    return value - 2 ** 32 if value & 0x80000000 else value


# ---- The peer ----

class Timer:
    def __init__(self, when, action):
        self.when, self.action = when, action

    def cancel(self):
        self.action = None


class Repeater:
    """Sends a message again at growing intervals until it is stopped or GIVE_UP has passed."""

    def __init__(self, peer, data, address, on_give_up, longest=T2):
        self.peer, self.data, self.address, self.longest = peer, data, address, longest
        self.interval = T1
        self.give_up_timer = peer.after(GIVE_UP, lambda: (self.stop(), on_give_up()))
        self.timer = peer.after(T1, self.again)

    def again(self):
        self.peer.send_sip(self.data, self.address, "again")
        self.interval = min(2 * self.interval, self.longest)
        self.timer = self.peer.after(self.interval, self.again)

    def stop(self):
        self.timer.cancel()
        self.give_up_timer.cancel()


class Call:
    """One dialog. States: calling, ringing, answered (200 sent, no ACK yet), up, cancelling, ended."""

    def __init__(self, call_id, incoming):
        self.call_id, self.incoming = call_id, incoming
        self.state = "ringing" if incoming else "calling"
        self.address = None  # where the other side's packets come from
        self.local = self.remote = ""  # From/To values as we write them, with tags
        self.target = ""  # the URI from their Contact
        self.local_cseq = random.randrange(1, 1000)
        self.remote_cseq = 0
        self.invite = None  # incoming: the request
        self.offer, self.codecs = None, []
        self.local_tag = secrets.token_hex(6)
        self.branch = self.ack = None  # outgoing: branch of the INVITE, and the ACK once it was sent
        self.invite_uri = ""
        self.provisional = self.cancel_sent = self.hangup_wanted = False
        self.repeater = None
        self.timers = []
        self.media = None
        self.answered_at = None


class Peer:
    """Registrar and call partner in one event loop; commands reach it through the `commands` queue."""

    def __init__(self, args, log):
        self.args, self.log = args, log
        self.sip = open_udp(args.ip, args.port)
        self.rtp = open_udp(args.ip, args.rtp_port)
        self.ip, self.port = self.sip.getsockname()
        self.rtp_port = self.rtp.getsockname()[1]
        self.commands = queue.Queue()
        self.timers, self.timer_order = [], itertools.count()
        self.running = True
        self.registration = None  # dict with uri, address, call_id, expires_at, timer
        self.nonces = set()
        self.answered = {}  # request key -> (response, address), to answer retransmissions the same way
        self.transactions = {}  # (branch, method) -> function that takes the response
        self.calls = {}  # by Call-ID, ended ones for a little while too
        self.active = None
        self.recordings = 0
        self.digits = ""  # every telephone-event digit received
        self.errors = 0

    # Event loop

    def at(self, when, action):
        timer = Timer(when, action)
        heapq.heappush(self.timers, (when, next(self.timer_order), timer))
        return timer

    def after(self, delay, action):
        return self.at(time.monotonic() + delay, action)

    def run(self, stdin=None):
        sources, typed = [self.sip, self.rtp], b""
        if stdin is not None:
            sources.append(stdin)
        while self.running:
            wait = min(0.1, self.timers[0][0] - time.monotonic()) if self.timers else 0.1
            for source in select.select(sources, [], [], max(0.0, wait))[0]:
                if source is stdin:
                    data = os.read(stdin, 1024)
                    if not data:  # end of input, for example started in the background
                        sources.remove(stdin)
                    *lines, typed = (typed + data).split(b"\n")
                    for line in lines:
                        self.commands.put(line.decode(errors="replace"))
                else:
                    self.guard(self.read_socket, source)
            while not self.commands.empty():
                self.guard(self.command, self.commands.get())
            while self.timers and self.timers[0][0] <= time.monotonic():
                action = heapq.heappop(self.timers)[2].action
                if action:
                    self.guard(action)

    def guard(self, action, *arguments):
        """A bug or an odd packet must not end the test session."""
        try:
            action(*arguments)
        except Exception:
            self.errors += 1
            self.log("internal error:\n" + traceback.format_exc())

    def read_socket(self, source):
        data, address = source.recvfrom(65535)
        if source is self.rtp:
            if self.active and self.active.media:
                self.active.media.receive(data, address)
        elif data.strip(b"\r\n\0 "):  # anything else is a keep-alive
            self.on_sip(data, address)

    def close(self):
        self.sip.close()
        self.rtp.close()

    def command(self, line):
        words = line.split()
        if not words:
            return
        if words[0] == "call":
            self.start_call()
        elif words[0] == "hangup":
            self.hangup()
        elif words[0] == "status":
            self.show_status()
        elif words[0] == "quit":
            self.quit()
        else:
            self.log("commands: call, hangup, status, quit")

    def quit(self):
        """End a call properly first; a second is enough for the other side to answer the BYE."""
        if self.active:
            self.hangup()
            self.after(1.0, self.stop)
        else:
            self.stop()

    def stop(self):
        if self.active:
            self.end_call(self.active, "quitting")
        self.running = False

    def show_status(self):
        if self.registration:
            left = self.registration["expires_at"] - time.monotonic()
            self.log(f"registered: {self.registration['uri']} at {show(self.registration['address'])}, "
                     f"{left:.0f} s left")
        else:
            self.log("registered: nobody")
        if self.active:
            direction = "from" if self.active.incoming else "to"
            self.log(f"call: {self.active.state}, {direction} {parse_address(self.active.remote)[0]}")
            if self.active.media:
                self.active.media.report(again=False)
        else:
            self.log("call: none")

    # Sending and receiving messages

    def send_sip(self, data, address, note=""):
        self.log_message("->", data, address, note)
        try:
            self.sip.sendto(data, address)
        except OSError as error:
            self.log(f"cannot send to {show(address)}: {error}")

    def send_rtp(self, data, address):
        try:
            self.rtp.sendto(data, address)
        except OSError as error:
            self.active.media.note(f"cannot send RTP to {show(address)}: {error}")

    def log_message(self, arrow, data, address, note=""):
        text = data.decode("utf-8", "replace")
        cseq = re.search(r"^CSeq\s*:\s*(.*?)\r?$", text, re.M | re.I)
        note = f" ({note})" if note else ""
        self.log(f"{arrow} {show(address)}  {text.lstrip().splitlines()[0]}  [{cseq[1] if cseq else '?'}]{note}")
        if self.args.verbose:
            self.log("\n".join("    | " + line for line in text.splitlines()), plain=True)

    def on_sip(self, data, address):
        try:
            message = SipMessage(data)
        except ValueError as error:
            self.log_message("<-", data, address, f"ignored: {error}")
            return
        message.address = address
        if message.status is not None:
            self.log_message("<-", data, address)
            self.on_response(message)
            return

        known = self.answered.get(request_key(message)) if message.method != "ACK" else None
        self.log_message("<-", data, address, "retransmission" if known else "")
        if known:
            self.send_sip(*known, "again")
            return
        try:
            message.via = parse_via(message.all("via")[0])
        except ValueError as error:
            self.log(f"ignored: {error}")
            return
        if message.method != "ACK" and not tag_of(message.get("from")):
            self.log("the From header has no tag")
            self.respond(message, 400, "Missing From Tag")
            return
        handler = {"REGISTER": self.on_register, "OPTIONS": self.on_options, "INVITE": self.on_invite,
                   "ACK": self.on_ack, "CANCEL": self.on_cancel, "BYE": self.on_bye}.get(message.method)
        if handler:
            handler(message)
        else:
            self.respond(message, 405, "Method Not Allowed", [ALLOW])

    def respond(self, request, status, reason, headers=(), body=b"", tag=None):
        """Answer a request and remember the answer. Returns what was sent and where to."""
        host, port, params = request.via
        source_ip, source_port = request.address
        vias = request.all("via")
        if "rport" in params:  # RFC 3581: answer to where the packet came from
            vias[0] = re.sub(r";\s*rport\s*(=[^;]*)?(?=;|$)", f";rport={source_port}", vias[0], count=1, flags=re.I)
            port = source_port
        if "rport" in params or host != source_ip:
            vias[0] = re.sub(r";\s*received\s*=[^;]*", "", vias[0], flags=re.I) + f";received={source_ip}"

        to = request.get("to")
        if status > 100 and not tag_of(to):
            to += f";tag={tag or secrets.token_hex(6)}"
        lines = [("Via", via) for via in vias]
        lines += [("From", request.get("from")), ("To", to), ("Call-ID", request.call_id),
                  ("CSeq", request.get("cseq")), ("Server", "sip-peer")]
        data = build_message(f"SIP/2.0 {status} {reason}", lines + list(headers), body)
        address = (source_ip, port)
        key = request_key(request)
        self.answered[key] = (data, address)
        self.after(GIVE_UP, lambda: self.forget_answer(key, data))
        self.send_sip(data, address)
        return data, address

    def forget_answer(self, key, data):
        if self.answered.get(key, (None,))[0] is data:
            del self.answered[key]

    def build_request(self, method, uri, call, cseq, branch, body=b""):
        headers = [("Via", f"SIP/2.0/UDP {self.ip}:{self.port};branch={branch};rport"), ("Max-Forwards", "70"),
                   ("From", call.local), ("To", call.remote), ("Call-ID", call.call_id), ("CSeq", f"{cseq} {method}")]
        if method == "INVITE":
            headers += [("Contact", self.contact()), ALLOW]
        headers.append(("User-Agent", "sip-peer"))
        return build_message(f"{method} {uri} SIP/2.0", headers, body)

    def contact(self):
        return f"<sip:peer@{self.ip}:{self.port}>"

    def on_response(self, message):
        try:
            branch = parse_via(message.all("via")[0])[2].get("branch")
        except ValueError as error:
            self.log(f"ignored: {error}")
            return
        action = self.transactions.get((branch, message.cseq_method))
        if action:
            action(message)
        else:
            self.log("ignored: this response belongs to no request of ours (check its Via branch and CSeq)")

    # Registrar

    def on_register(self, request):
        credentials = parse_digest(request.get("authorization"))
        if credentials.get("nonce") not in self.nonces:
            # No credentials, or a nonce from before this tool was restarted ("stale": just try again).
            nonce = secrets.token_hex(16)
            self.nonces.add(nonce)
            challenge = f'Digest realm="{self.args.realm}", nonce="{nonce}", algorithm=MD5, qop="auth"'
            if credentials:
                challenge += ", stale=true"
            self.respond(request, 401, "Unauthorized", [("WWW-Authenticate", challenge)])
            return
        problem = self.check_credentials(request, credentials)
        if problem:
            self.log(f"registration refused: {problem}")
            self.respond(request, 403, "Forbidden")
            return

        contacts = request.all("contact")
        if not contacts:  # a question about the current registration
            headers = []
            if self.registration:
                left = round(self.registration["expires_at"] - time.monotonic())
                headers = [("Contact", f"<{self.registration['uri']}>;expires={left}")]
            self.respond(request, 200, "OK", headers)
            return
        uri, params = parse_address(contacts[0])
        expires = params.get("expires") or request.get("expires") or "3600"
        if not expires.isdigit():
            self.respond(request, 400, "Bad Expires")
            return
        if uri == "*" and expires != "0":
            self.respond(request, 400, "Contact * Needs Expires 0")
            return
        expires = int(expires)
        headers = [("Expires", expires)]
        if expires:
            shown = contacts[0] if "expires" in params else f"<{uri}>;expires={expires}"
            headers.insert(0, ("Contact", shown))
        self.respond(request, 200, "OK", headers)
        self.remember_registration(request, uri, expires)

    def check_credentials(self, request, credentials):
        """Say what is wrong with the credentials, or return None when they are right."""
        qop = credentials.get("qop", "")
        if credentials.get("username") != self.args.user:
            return f"the user is {credentials.get('username')!r}, not {self.args.user!r}"
        if credentials.get("realm") != self.args.realm:
            return f"the realm is {credentials.get('realm')!r}, not {self.args.realm!r}"
        if qop not in ("", "auth") or credentials.get("algorithm", "MD5").upper() != "MD5":
            return "only MD5 with qop=auth or without qop is supported"
        if qop and not (credentials.get("nc") and credentials.get("cnonce")):
            return "qop=auth needs nc and cnonce"
        if credentials.get("uri") != request.uri:
            self.log(f"note: the digest is for {credentials.get('uri')!r}, but the request goes to {request.uri!r}")
        expected = digest_response(self.args.user, self.args.realm, self.args.password, request.method,
                                   credentials.get("uri", ""), credentials["nonce"], qop,
                                   credentials.get("nc", ""), credentials.get("cnonce", ""))
        if not hmac.compare_digest(expected.encode(), credentials.get("response", "").lower().encode()):
            return "wrong password (or a wrong digest calculation)"
        return None

    def remember_registration(self, request, uri, expires):
        old = self.registration
        if old:
            old["timer"].cancel()
        self.registration = None
        if not expires:
            self.log("the watch unregistered")
            return
        self.registration = {"uri": uri, "address": request.address, "call_id": request.call_id,
                             "expires_at": time.monotonic() + expires,
                             "timer": self.after(expires, self.registration_expired)}
        self.log(f"registered {uri} at {show(request.address)} for {expires} s")
        fresh = not old or old["call_id"] != request.call_id
        if fresh and self.args.call_after is not None:
            self.after(self.args.call_after, self.start_call)

    def registration_expired(self):
        self.log("the registration expired")
        self.registration = None

    def on_options(self, request):
        self.respond(request, 200, "OK", [ALLOW, ("Accept", "application/sdp"), ("Contact", self.contact())])

    # Calls from the watch

    def on_invite(self, request):
        known = self.calls.get(request.call_id)
        if tag_of(request.get("to")):
            if known and known.state == "up" and self.in_dialog(known, request):
                self.log("changing a running call (re-INVITE) is not supported; the call goes on as it was")
                self.respond(request, 488, "Not Acceptable Here")
            else:
                self.respond(request, 481, "Call Does Not Exist")
            return
        if known:  # a very late retransmission, or a Call-ID used twice
            self.log("ignored: this Call-ID was already used for another INVITE")
            self.respond(request, 482, "Loop Detected")
            return

        number = uri_user(request.uri)
        call = Call(request.call_id, incoming=True)
        call.invite, call.address, call.remote_cseq = request, request.address, request.cseq
        call.remote, call.local = request.get("from"), f"{request.get('to')};tag={call.local_tag}"
        contacts = request.all("contact")
        if contacts:
            call.target = parse_address(contacts[0])[0]
        else:
            self.log("the INVITE has no Contact header, which it must have")
            call.target = parse_address(call.remote)[0]
        self.calls[call.call_id] = call
        self.log(f"call from {parse_address(call.remote)[0]} to {number!r}")
        self.respond(request, 100, "Trying")

        if self.active:
            self.log('another call is active, so this one is refused; type "hangup" if that call is stale')
            self.refuse(call, 486, "Busy Here")
            return
        if number.startswith("9"):
            self.refuse(call, 486, "Busy Here")
            return
        if request.body:
            call.offer = Sdp(request.body)
            call.codecs = [c for c in (PCMA, PCMU) if c in call.offer.codecs]
            if not call.codecs:
                self.log("the offer has neither PCMA nor PCMU over RTP/AVP")
                self.refuse(call, 488, "Not Acceptable Here")
                return
        else:
            self.log("the INVITE has no SDP; the 200 will make the offer and the ACK must answer it")
            call.codecs = [PCMA, PCMU]

        self.active = call
        self.respond(request, 180, "Ringing", [("Contact", self.contact())], tag=call.local_tag)
        if number.startswith("8"):
            self.log("ringing forever; waiting for CANCEL")
        else:
            hangup_after = 5.0 if number.startswith("7") else self.args.hangup_after
            call.timers.append(self.after(self.args.answer_after, lambda: self.answer(call, hangup_after)))

    def answer(self, call, hangup_after):
        event_pt = call.offer.event_pt if call.offer else EVENT_PT
        body = build_sdp(self.ip, self.rtp_port, call.codecs, event_pt, call.offer)
        self.send_final(call, 200, "OK", [("Contact", self.contact()), ALLOW], body)
        call.state = "answered"
        self.start_media(call, call.offer, call.codecs, hangup_after)

    def send_final(self, call, status, reason, headers=(), body=b""):
        """Send the final answer to an INVITE; it is repeated until the ACK comes."""
        data, address = self.respond(call.invite, status, reason, headers, body, tag=call.local_tag)
        call.repeater = Repeater(self, data, address, lambda: self.no_ack(call))

    def no_ack(self, call):
        self.log(f"no ACK came within {GIVE_UP:.0f} s")
        if call.state == "answered":
            self.send_bye(call)

    def refuse(self, call, status, reason):
        self.send_final(call, status, reason)
        self.end_call(call, f"refused with {status}")

    def on_ack(self, request):
        call = self.calls.get(request.call_id)
        if not call or not call.incoming or request.cseq != call.invite.cseq:
            self.log("this ACK belongs to no call that waits for one")
            return
        if not self.in_dialog(call, request):
            return
        if call.repeater:
            call.repeater.stop()
        if call.state != "answered":
            return
        call.state = "up"
        self.log("call is up")
        if not call.offer and request.body:
            sdp = Sdp(request.body)
            call.media.set_remote(sdp, sdp.codecs, call.address[0])
        if call.hangup_wanted:
            self.send_bye(call)

    def in_dialog(self, call, request):
        """Check the tags, as a strict server does."""
        theirs, ours = tag_of(request.get("from")), tag_of(request.get("to"))
        if (theirs, ours) == (tag_of(call.remote), tag_of(call.local)):
            return True
        self.log(f"wrong tags in this {request.method}: From {theirs!r}, To {ours!r}; "
                 f"expected From {tag_of(call.remote)!r}, To {tag_of(call.local)!r}")
        return False

    def on_cancel(self, request):
        call = self.calls.get(request.call_id)
        if not call or not call.incoming or call.invite.cseq != request.cseq:
            self.respond(request, 481, "Call Does Not Exist")
            return
        if call.invite.via[2].get("branch") != request.via[2].get("branch"):
            self.log("the CANCEL must have the same Via branch as the INVITE")
            self.respond(request, 481, "Call Does Not Exist")
            return
        self.respond(request, 200, "OK", tag=call.local_tag)
        if call.state == "ringing":
            self.send_final(call, 487, "Request Terminated")
            self.end_call(call, "cancelled by the watch")
        else:
            self.log("too late to cancel: the INVITE was already answered")

    def on_bye(self, request):
        call = self.calls.get(request.call_id)
        if not call or not self.in_dialog(call, request):
            self.respond(request, 481, "Call Does Not Exist")
            return
        if request.cseq < call.remote_cseq:
            self.log(f"the CSeq went back from {call.remote_cseq} to {request.cseq}")
            self.respond(request, 500, "CSeq Out Of Order")
            return
        if request.cseq == call.remote_cseq:
            self.log("note: the BYE must have a higher CSeq than the INVITE")
        call.remote_cseq = request.cseq
        self.respond(request, 200, "OK")
        if call.state == "ringing":
            self.send_final(call, 487, "Request Terminated")
        elif call.repeater:
            call.repeater.stop()
        self.end_call(call, "the watch hung up")

    # Calls to the watch

    def start_call(self):
        if self.active:
            self.log("there is a call already")
            return
        if not self.registration:
            self.log("cannot call: the watch is not registered")
            return
        call = Call(f"{secrets.token_hex(12)}@{self.ip}", incoming=False)
        call.address = self.registration["address"]
        call.invite_uri = call.target = self.registration["uri"]
        call.local = f'"SIP peer" <sip:100@{self.ip}:{self.port}>;tag={call.local_tag}'
        call.remote = f"<sip:{self.args.user}@{self.ip}:{self.port}>"
        call.branch = new_branch()
        self.calls[call.call_id] = self.active = call
        body = build_sdp(self.ip, self.rtp_port, [PCMA, PCMU], EVENT_PT)
        data = self.build_request("INVITE", call.invite_uri, call, call.local_cseq, call.branch, body)
        self.log(f"calling {call.invite_uri}")
        self.transactions[call.branch, "INVITE"] = lambda response: self.on_invite_response(call, response)
        self.send_sip(data, call.address)
        call.repeater = Repeater(self, data, call.address, lambda: self.end_call(call, "the watch did not respond"),
                                 longest=GIVE_UP)

    def on_invite_response(self, call, response):
        if response.status < 200:
            call.repeater.stop()
            if call.state == "ended":
                return
            if not call.provisional:
                call.provisional = True
                call.timers.append(self.after(RING_LIMIT, self.hangup))
            if call.state == "calling" and response.status > 100:
                call.state = "ringing"
                self.log("the watch is ringing")
            if call.state == "cancelling":
                self.send_cancel(call)
            return
        if call.ack:  # the final response came again, so our ACK was lost
            self.send_sip(call.ack, call.address, "again")
            return

        call.repeater.stop()
        if not tag_of(response.get("to")):
            self.log("the final response has no To tag, which it must have")
        call.remote = response.get("to")
        if response.status >= 300:
            call.ack = self.build_request("ACK", call.invite_uri, call, call.local_cseq, call.branch)
            self.send_sip(call.ack, call.address)
            cancelled = call.state == "cancelling"
            self.end_call(call, "cancelled" if cancelled else
                          f"the watch rejected the call: {response.status} {response.reason}")
            return

        contacts = response.all("contact")
        if contacts:
            call.target = parse_address(contacts[0])[0]
        else:
            self.log("the 200 has no Contact header, which it must have")
        call.ack = self.build_request("ACK", call.target, call, call.local_cseq, new_branch())
        self.send_sip(call.ack, call.address)
        if call.state in ("cancelling", "ended"):
            self.log("the watch answered while the call was being cancelled")
            self.send_bye(call)
            return
        call.state = "up"
        sdp = Sdp(response.body)
        if not sdp.codecs or not sdp.port:
            self.log("the watch's answer has no usable audio in its SDP")
            self.send_bye(call)
            return
        self.log("the watch answered; call is up")
        self.start_media(call, sdp, sdp.codecs, self.args.hangup_after)

    def send_cancel(self, call):
        """Same branch, CSeq number and To (still without a tag) as the INVITE."""
        if call.cancel_sent:
            return
        call.cancel_sent = True
        data = self.build_request("CANCEL", call.invite_uri, call, call.local_cseq, call.branch)
        self.send_request("CANCEL", call.branch, data, call.address)
        call.timers.append(self.after(GIVE_UP, lambda: self.end_call(call, "cancelled, but never confirmed")))

    def send_request(self, method, branch, data, address):
        """Send a BYE or CANCEL and repeat it until it is answered."""
        repeater = Repeater(self, data, address, lambda: finish(f"no answer to our {method}"))

        def finish(problem):
            repeater.stop()
            self.transactions.pop((branch, method), None)
            if problem:
                self.log(problem)

        def on_response(response):
            if response.status >= 200:
                finish("" if response.status < 300 else f"our {method} got {response.status} {response.reason}")

        self.transactions[branch, method] = on_response
        self.send_sip(data, address)

    # Both directions

    def start_media(self, call, sdp, codecs, hangup_after):
        while select.select([self.rtp], [], [], 0)[0]:  # drop what is left of an earlier call
            self.rtp.recvfrom(65535)
        call.answered_at = time.monotonic()
        call.media = Media(self, sdp, codecs, call.address[0])
        if hangup_after is not None:
            call.timers.append(self.after(hangup_after, self.hangup))

    def hangup(self):
        """End the active call in the way its state asks for."""
        call = self.active
        if not call:
            self.log("there is no call")
        elif call.state == "up":
            self.send_bye(call)
        elif call.state == "answered":  # a BYE may only follow the ACK
            self.log("hanging up as soon as the ACK arrives")
            call.hangup_wanted = True
        elif call.incoming:
            self.refuse(call, 603, "Decline")
        elif call.state != "cancelling":
            call.state = "cancelling"
            if call.provisional:
                self.send_cancel(call)
            else:
                self.log("cancelling as soon as the watch responds")

    def send_bye(self, call):
        call.local_cseq += 1
        branch = new_branch()
        data = self.build_request("BYE", call.target, call, call.local_cseq, branch)
        self.send_request("BYE", branch, data, call.address)
        self.end_call(call, "we hung up")

    def end_call(self, call, why):
        if call.state == "ended":
            return
        call.state = "ended"
        for timer in call.timers:
            timer.cancel()
        if not call.incoming:
            call.repeater.stop()
        if call.media:
            call.media.close()
            why += f", after {time.monotonic() - call.answered_at:.1f} s"
        if self.active is call:
            self.active = None
        self.log(f"call ended: {why}")
        self.after(2 * GIVE_UP, lambda: self.forget_call(call))

    def forget_call(self, call):
        self.calls.pop(call.call_id, None)
        self.transactions.pop((call.branch, "INVITE"), None)


def request_key(request):
    """What a retransmission has in common with the original.

    The credentials are part of it, so a client that forgets to raise the CSeq when it adds them still gets
    an answer of its own.
    """
    return (request.call_id, request.cseq, request.method, tag_of(request.get("from")), request.get("authorization"))


def new_branch():
    return "z9hG4bK" + secrets.token_hex(8)


def show(address):
    return f"{address[0]}:{address[1]}"


def open_udp(ip, port):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.bind((ip, port))
    except OSError as error:
        sock.close()
        raise OSError(f"cannot use {ip}:{port}: {error.strerror}") from error
    return sock


def default_ip():
    """The address of the interface with the default route. Connecting a UDP socket sends nothing."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        try:
            sock.connect(("192.0.2.1", 9))
        except OSError:
            return None
        return sock.getsockname()[0]


def print_log(text, plain=False):
    if not plain:
        now = time.time()
        text = f"{time.strftime('%H:%M:%S', time.localtime(now))}.{int(now * 1000) % 1000:03d} {text}"
    print(text, flush=True)


# ---- Self-test ----

class SelfTestError(Exception):
    pass


def check(condition, text):
    if not condition:
        raise SelfTestError(text)
    print(f"ok  {text}", flush=True)


def require(condition, text):
    """A check that is only worth a line when it fails."""
    if not condition:
        raise SelfTestError(text)


class TestClient:
    """A minimal scripted SIP phone. It writes its messages by hand and is strict about what it gets back."""

    def __init__(self, peer):
        self.peer = peer
        self.server = (peer.ip, peer.port)
        self.sip, self.rtp = open_udp("127.0.0.1", 0), open_udp("127.0.0.1", 0)
        self.port, self.rtp_port = self.sip.getsockname()[1], self.rtp.getsockname()[1]
        self.seen = set()
        self.sequence, self.timestamp = 65500, 2 ** 32 - 4000  # both wrap around during the test
        self.contact = f"<sip:watch@127.0.0.1:{self.port}>"

    def close(self):
        self.sip.close()
        self.rtp.close()

    def send(self, data):
        self.sip.sendto(data, self.server)

    def request(self, method, uri, call_id, cseq, to, extra="", body="", branch=None):
        """Send a request; returns its bytes, to send them again, and its Via branch."""
        branch = branch or new_branch()
        text = (f"{method} {uri} SIP/2.0\r\nVia: SIP/2.0/UDP 127.0.0.1:{self.port};rport;branch={branch}\r\n"
                f"Max-Forwards: 70\r\nFrom: <sip:watch@{self.peer.ip}>;tag=t{call_id}\r\nTo: {to}\r\n"
                f"Call-ID: {call_id}\r\nCSeq: {cseq} {method}\r\nContact: {self.contact}\r\n{extra}"
                f"Content-Length: {len(body)}\r\n\r\n{body}")
        self.send(text.encode())
        return text.encode(), branch

    def receive(self, timeout=3.0, repeats=False):
        """The next message; exact repeats are skipped unless asked for."""
        deadline = time.monotonic() + timeout
        while True:
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([self.sip], [], [], left)[0]:
                raise SelfTestError(f"nothing came within {timeout} s")
            data = self.sip.recv(65535)
            if repeats or data not in self.seen:
                break
        self.seen.add(data)
        head, _, body = data.partition(b"\r\n\r\n")
        require(b"\n" not in head.replace(b"\r\n", b""), "line ends are CRLF")
        length = re.search(rb"\r\nContent-Length: (\d+)", head)
        require(length and int(length[1]) == len(body), "Content-Length matches the body")
        message = SipMessage(data)
        message.data = data
        return message

    def expect(self, status, method, branch=None, **options):
        message = self.receive(**options)
        require((message.status, message.cseq_method) == (status, method),
                f"expected {status} for {method}, got {message.start!r} for {message.cseq_method}")
        via = message.get("via")
        require(f"rport={self.port}" in via and "received=127.0.0.1" in via, f"rport and received in {via!r}")
        require(not branch or f"branch={branch}" in via, "the Via branch is copied")
        require(status == 100 or tag_of(message.get("to")), "a To tag in the response")
        return message

    def expect_request(self, method, **options):
        message = self.receive(**options)
        require(message.method == method, f"expected {method}, got {message.start!r}")
        return message

    def reply(self, request, status, reason, extra="", body=""):
        to = request.get("to")
        if status > 100 and not tag_of(to):
            to += ";tag=clienttag"
        self.send((f"SIP/2.0 {status} {reason}\r\nVia: {request.get('via')}\r\nFrom: {request.get('from')}\r\n"
                   f"To: {to}\r\nCall-ID: {request.call_id}\r\nCSeq: {request.get('cseq')}\r\n{extra}"
                   f"Content-Length: {len(body)}\r\n\r\n{body}").encode())

    def register(self, call_id, password, cseq=1, qop=True, expires=60):
        """Both steps of a registration; returns the second request."""
        uri, to = f"sip:{self.peer.ip}", f"<sip:watch@{self.peer.ip}>"
        self.request("REGISTER", uri, call_id, cseq, to, f"Expires: {expires}\r\n")
        challenge = parse_digest(self.expect(401, "REGISTER").get("www-authenticate"))
        require(challenge.get("realm") == "sip-peer" and challenge.get("qop") == "auth", "a usable challenge")
        extra = ("auth", "00000001", "abcdef") if qop else ()
        answer = digest_response("watch", "sip-peer", password, "REGISTER", uri, challenge["nonce"], *extra)
        header = (f'Authorization: Digest username="watch", realm="sip-peer", nonce="{challenge["nonce"]}", '
                  f'uri="{uri}", response="{answer}"')
        if qop:
            header += ', qop=auth, nc=00000001, cnonce="abcdef"'
        return self.request("REGISTER", uri, call_id, cseq + 1, to, f"{header}\r\nExpires: {expires}\r\n")[0]

    def sdp(self):
        return (f"v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
                f"m=audio {self.rtp_port} RTP/AVP 0 8 96\r\na=rtpmap:0 PCMU/8000\r\na=rtpmap:8 PCMA/8000\r\n"
                f"a=rtpmap:96 telephone-event/8000\r\na=ptime:20\r\n")

    def invite(self, number, call_id):
        uri = f"sip:{number}@{self.peer.ip}"
        return self.request("INVITE", uri, call_id, 1, f"<{uri}>", "Content-Type: application/sdp\r\n", self.sdp())

    def idle(self):
        """Wait until the peer has ended the call, which it does just after its last message."""
        deadline = time.monotonic() + 1.0
        while self.peer.active and time.monotonic() < deadline:
            time.sleep(0.01)
        while select.select([self.rtp], [], [], 0)[0]:  # audio of that call must not count for the next
            self.rtp.recv(2048)
        return self.peer.active is None

    def exchange_rtp(self, address, packets, seconds):
        """Send (payload type, payload) or None for a lost packet every 20 ms; return what arrived."""
        arrived, start, packets = [], time.monotonic(), list(packets)
        next_send = start
        while time.monotonic() < start + seconds:
            if packets and time.monotonic() >= next_send:
                packet = packets.pop(0)
                if packet:
                    header = struct.pack(">BBHII", 0x80, packet[0], self.sequence, self.timestamp, 0x1234)
                    self.rtp.sendto(header + packet[1], address)
                self.sequence = (self.sequence + 1) & 0xFFFF
                self.timestamp = (self.timestamp + FRAME) & 0xFFFFFFFF
                next_send += FRAME_TIME
            if select.select([self.rtp], [], [], 0.002)[0]:
                data, source = self.rtp.recvfrom(2048)
                require(source == address, "RTP comes from the port in the SDP")
                arrived.append(struct.unpack(">BBHII", data[:12]) + (data[12:],))
        return arrived


def check_stream(packets, codec, text):
    require(len(packets) > 50, f"expected a stream of RTP packets, got {len(packets)}")
    for before, after in zip(packets, packets[1:]):
        require((after[2] - before[2]) & 0xFFFF == 1, "RTP sequence numbers go up by 1")
        require((after[3] - before[3]) & 0xFFFFFFFF == FRAME, "RTP timestamps go up by 160")
        require(after[4] == before[4], "the SSRC stays the same")
    require(all(p[0] == 0x80 and p[1] & 0x7F == codec and len(p[5]) == FRAME for p in packets), "RTP format")
    check(True, f"{text}: {len(packets)} RTP packets in sequence, constant SSRC")


def test_basics():
    known = digest_response("Mufasa", "testrealm@host.com", "Circle Of Life", "GET", "/dir/index.html",
                            "dcd98b7102dd2f0e8b11d0f600bfb0c093", "auth", "00000001", "0a4f113b")
    check(known == "6629fae49393a05397450978507c4ef1", "digest matches the example in RFC 2617")
    check([alaw_decode(c) for c in (0xD5, 0x55, 0xAA)] == [8, -8, 32256]
          and [ulaw_decode(c) for c in (0xFF, 0x80, 0x00)] == [0, 32124, -32124]
          and all(alaw_encode(alaw_decode(c)) == c for c in range(256))
          and all(ulaw_encode(ulaw_decode(c)) == c for c in range(256) if c != 0x7F),  # 0x7F is a second zero
          "G.711 tables")


def test_registrar(client):
    client.register("reg-wrong", "nonsense")
    client.expect(403, "REGISTER")
    check(client.peer.registration is None, "REGISTER with a wrong password gets 403")
    client.register("reg-noqop", "watch1234", qop=False)
    client.expect(200, "REGISTER")
    check(True, "REGISTER without qop is accepted")
    again = client.register("reg", "watch1234", cseq=10)
    first = client.expect(200, "REGISTER")
    require(first.get("expires") == "60" and client.contact in first.get("contact"), "Contact and Expires echoed")
    client.send(again)
    second = client.expect(200, "REGISTER", repeats=True)
    check(first.data == second.data, "REGISTER with digest gets 200, and the same again when retransmitted")

    client.send((f"OPTIONS sip:{client.peer.ip} SIP/2.0\r\n"
                 f"v: SIP/2.0/UDP 127.0.0.1:{client.port};rport;branch=z9hG4bKo\r\n"
                 "f: <sip:watch@x>;tag=1\r\nT: <sip:peer@x>\r\ni: options\r\ncseq: 1 OPTIONS\r\nl: 0\r\n\r\n").encode())
    client.expect(200, "OPTIONS")
    check(True, "OPTIONS with compact header names gets 200")


def test_incoming_call(client, recording):
    peer = client.peer
    invite, branch = client.invite("123", "in1")
    client.expect(100, "INVITE", branch)
    ringing = client.expect(180, "INVITE", branch)
    client.send(invite)
    client.expect(180, "INVITE", repeats=True)
    ok = client.expect(200, "INVITE", branch)
    require(ringing.get("to") == ok.get("to"), "180 and 200 have the same To tag")
    require(client.expect(200, "INVITE", repeats=True).data == ok.data, "the 200 is repeated until the ACK")
    target, answer = parse_address(ok.get("contact"))[0], Sdp(ok.body)
    require(target == f"sip:peer@{peer.ip}:{peer.port}", "Contact in the 200")
    require((answer.host, answer.port, answer.codecs, answer.event_pt) == (peer.ip, peer.rtp_port, [8, 0], 96),
            "the SDP answer")
    client.request("ACK", target, "in1", 1, ok.get("to"))
    check(True, "INVITE: 100, 180, 200 with SDP, repeated until the ACK")

    # A second of sweep-like audio with one lost packet, and a key press; the echo must be the same bytes.
    tone = encode(PCMA, [round(9000 * math.sin(i * i / 40000)) for i in range(RATE)])
    frames = [(PCMA, tone[i:i + FRAME]) for i in range(0, RATE, FRAME)]
    frames[20] = None
    event_time = client.timestamp
    arrived = client.exchange_rtp((answer.host, answer.port), frames, 1.0)
    for duration, flags in ((160, 0), (800, 0), (960, 0x80), (960, 0x80), (960, 0x80)):
        header = struct.pack(">BBHII", 0x80, 96, client.sequence, event_time + 8000 & 0xFFFFFFFF, 0x1234)
        client.rtp.sendto(header + struct.pack(">BBH", 5, flags | 10, duration), (answer.host, answer.port))
        client.sequence = (client.sequence + 1) & 0xFFFF
    arrived += client.exchange_rtp((answer.host, answer.port), [], 1.3)
    # The call began a moment before, so the first packets are waiting in the socket and come first.
    check_stream(arrived, PCMA, "echo")
    sound = b"".join(p[5] for p in arrived)
    silence = encode(PCMA, [0] * FRAME)
    expected = tone[:20 * FRAME] + silence + tone[21 * FRAME:]
    check(expected in sound, "the echo is what was sent, with silence for the lost packet")
    media = peer.active.media
    check((media.lost, media.late, peer.digits) == (1, 0, "5"), "1 packet counted as lost; digit 5 received once")

    bye = client.request("BYE", target, "in1", 2, ok.get("to"))[0]
    client.expect(200, "BYE")
    client.send(bye)
    client.expect(200, "BYE", repeats=True)
    check(client.idle(), "BYE gets 200, also when retransmitted")
    with wave.open(recording) as wav:
        require((wav.getframerate(), wav.getnchannels(), wav.getsampwidth()) == (RATE, 1, 2), "WAV format")
        samples = struct.unpack(f"<{wav.getnframes()}h", wav.readframes(wav.getnframes()))
    check(encode(PCMA, samples) == expected, "the recording is what was sent")


def test_dialled_numbers(client):
    invite, branch = client.invite("900", "busy")
    client.expect(100, "INVITE")
    busy = client.expect(486, "INVITE")
    client.expect(486, "INVITE", repeats=True)
    client.request("ACK", f"sip:900@{client.peer.ip}", "busy", 1, busy.get("to"), branch=branch)
    check(client.idle(), "9...: 486, repeated until the ACK")

    invite, branch = client.invite("800", "cancel")
    client.expect(100, "INVITE")
    client.expect(180, "INVITE")
    uri = f"sip:800@{client.peer.ip}"
    client.request("CANCEL", uri, "cancel", 1, f"<{uri}>", branch=branch)
    client.expect(200, "CANCEL")
    ended = client.expect(487, "INVITE")
    client.request("ACK", uri, "cancel", 1, ended.get("to"), branch=branch)
    check(client.idle(), "8...: CANCEL gets 200 and the INVITE 487")

    client.invite("700", "short")
    client.expect(100, "INVITE")
    client.expect(180, "INVITE")
    ok = client.expect(200, "INVITE")
    start = time.monotonic()
    client.request("ACK", parse_address(ok.get("contact"))[0], "short", 1, ok.get("to"))
    bye = client.expect_request("BYE", timeout=7.0)
    client.reply(bye, 200, "OK")
    require(bye.get("from") == ok.get("to") and tag_of(bye.get("to")) == "tshort", "From and To swapped in the BYE")
    require(f"<{bye.uri}>" == client.contact, "the BYE goes to the Contact")
    elapsed = time.monotonic() - start
    check(4.5 < elapsed < 5.5 and client.idle(), "7...: BYE after 5 seconds, with From and To swapped")


def test_outgoing_calls(client):
    peer = client.peer
    peer.args.media = "tone"
    peer.commands.put("call")
    invite = client.expect_request("INVITE")
    offer = Sdp(invite.body)
    require(f"<{invite.uri}>" == client.contact, "the INVITE goes to the registered Contact")
    require((offer.host, offer.port, offer.codecs) == (peer.ip, peer.rtp_port, [8, 0]), "the SDP offer")
    client.reply(invite, 100, "Trying")
    client.reply(invite, 180, "Ringing")
    extra = f"Contact: {client.contact}\r\nContent-Type: application/sdp\r\n"
    client.reply(invite, 200, "OK", extra, client.sdp())  # lists PCMU first, so that is what must arrive
    ack = client.expect_request("ACK")
    require(ack.cseq == invite.cseq and tag_of(ack.get("to")) == "clienttag", "the ACK fits the INVITE")
    require(ack.get("via") != invite.get("via"), "the ACK for a 200 has a branch of its own")
    client.reply(invite, 200, "OK", extra, client.sdp())
    client.expect_request("ACK", repeats=True)
    check(True, "the peer calls: INVITE, ACK, and the ACK again for a repeated 200")

    arrived = client.exchange_rtp((offer.host, offer.port), [(PCMU, b"\xff" * FRAME)] * 100, 2.2)
    check_stream(arrived, PCMU, "tone")
    sound = decode(PCMU, b"".join(p[5] for p in arrived))
    second = sound[:RATE]
    crossings = sum(1 for a, b in zip(second, second[1:]) if a < 0 <= b)
    check(435 <= crossings <= 440 and not any(sound[RATE:2 * RATE]), "the tone is 440 Hz, a second on and a second off")

    peer.commands.put("hangup")
    bye = client.expect_request("BYE")
    client.reply(bye, 200, "OK")
    require(bye.cseq == invite.cseq + 1 and bye.get("from") == invite.get("from")
            and tag_of(bye.get("to")) == "clienttag", "the BYE belongs to the call")
    check(client.idle(), "hangup sends BYE with the next CSeq")

    peer.commands.put("call")
    invite = client.expect_request("INVITE")
    client.reply(invite, 486, "Busy Here")
    ack = client.expect_request("ACK")
    check(ack.get("via") == invite.get("via") and client.idle(), "a rejected call is acknowledged")

    peer.commands.put("call")
    invite = client.expect_request("INVITE")
    client.reply(invite, 180, "Ringing")
    peer.commands.put("hangup")
    cancel = client.expect_request("CANCEL")
    require(cancel.get("via") == invite.get("via") and cancel.cseq == invite.cseq, "the CANCEL fits the INVITE")
    client.reply(cancel, 200, "OK")
    client.reply(invite, 487, "Request Terminated")
    client.expect_request("ACK")
    check(client.idle(), "hangup before the answer sends CANCEL")


def selftest(verbose):
    """Run the peer in a thread and a scripted client against it. The peer's log is shown if something fails."""
    log_lines = []

    def keep_log(text, plain=False):
        log_lines.append(text if plain else f"{time.monotonic() - start:7.3f} {text}")
        if verbose:
            print("    " + log_lines[-1], flush=True)

    start = time.monotonic()
    peer = client = thread = None
    try:
        with tempfile.TemporaryDirectory() as folder:
            recording = os.path.join(folder, "received.wav")
            args = make_parser().parse_args(["--ip", "127.0.0.1", "--port", "0", "--rtp-port", "0",
                                             "--answer-after", "0.3", "--record", recording])
            args.verbose = verbose
            try:
                test_basics()
                peer = Peer(args, keep_log)
                client = TestClient(peer)
                thread = threading.Thread(target=peer.run, daemon=True)
                thread.start()
                test_registrar(client)
                test_incoming_call(client, recording)
                test_dialled_numbers(client)
                test_outgoing_calls(client)
                peer.commands.put("quit")
                thread.join(3.0)
                check(not thread.is_alive() and not peer.errors, "the peer quits, without internal errors")
            finally:
                if peer:
                    peer.running = False
                    if thread:
                        thread.join(1.0)
                    peer.close()
                if client:
                    client.close()
    except Exception as error:
        if not verbose:
            print("The peer's log:\n" + "\n".join("    " + line for line in log_lines))
        if not isinstance(error, SelfTestError):
            traceback.print_exc(file=sys.stdout)
        print(f"SELFTEST FAILED: {error}")
        return 1
    print("SELFTEST OK")
    return 0


# ---- Command line ----

def make_parser():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--ip", help="address to bind and advertise (default: that of the default route)")
    parser.add_argument("--port", type=int, default=5060, help="SIP port (default: 5060)")
    parser.add_argument("--rtp-port", type=int, default=40000, help="audio port (default: 40000)")
    parser.add_argument("--user", default="watch", help="account name (default: watch)")
    parser.add_argument("--password", default="watch1234", help="account password (default: watch1234)")
    parser.add_argument("--realm", default="sip-peer", help="digest realm (default: sip-peer)")
    parser.add_argument("--media", choices=("echo", "tone", "both"), default="echo",
                        help="echo with one second delay, a 440 Hz tone, or both (default: echo)")
    parser.add_argument("--answer-after", type=float, default=1.5, metavar="S", help="ring this long (default: 1.5)")
    parser.add_argument("--hangup-after", type=float, metavar="S", help="hang up this long after the answer")
    parser.add_argument("--call-after", type=float, metavar="S", help="call the watch this long after it registers")
    parser.add_argument("--record", metavar="FILE.wav", help="save the received audio (next calls: FILE-2.wav, ...)")
    parser.add_argument("-v", "--verbose", action="store_true", help="show whole SIP messages")
    parser.add_argument("--selftest", action="store_true", help="check this tool on localhost and exit")
    return parser


def main():
    parser = make_parser()
    args = parser.parse_args()
    if args.selftest:
        return selftest(args.verbose)
    args.ip = args.ip or default_ip()
    if not args.ip or args.ip == "0.0.0.0":
        parser.error("give this computer's address on the watch's network with --ip")
    try:
        peer = Peer(args, print_log)
    except OSError as error:
        parser.error(str(error))

    print_log(f"SIP on {peer.ip}:{peer.port}, audio on port {peer.rtp_port}, media mode {args.media}")
    print_log(f"on the watch set server {peer.ip}:{peer.port}, user {args.user}, password {args.password}")
    print_log("commands: call, hangup, status, quit")
    stdin = sys.stdin.fileno() if sys.stdin else None
    try:
        peer.run(stdin)
    except KeyboardInterrupt:
        print()
        peer.quit()
        peer.run()  # until the call has ended
    finally:
        peer.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
