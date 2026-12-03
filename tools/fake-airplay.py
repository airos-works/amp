#!/usr/bin/env python3
"""A stand-in AirPlay 2 receiver for testing Amp's sender without a speaker.

It does what a HomePod does with a sender that pairs "transiently": SRP pair-setup with
PIN 3939, the ChaCha20-Poly1305 RTSP channel, the bplist SETUPs, RECORD, FLUSH,
SET_PARAMETER, GET_PARAMETER volume and /feedback; it asks the sender for the time, takes
the sync packets, asks once for a packet again, and decrypts and decodes the audio (ALAC
uncompressed frames, or L16). When the sender tears the session down (or on Ctrl-C) it
prints what it saw as JSON: packets, gaps, latency, flushes, volume, the tone's frequency.

    python3 tools/fake-airplay.py [--port 7000] [--name "Fake AirPlay"]

Needs python3-cryptography. Advertising over mDNS is not done: point Amp at it with
AMP_SPEAKERS_EXTRA="airplay:Fake AirPlay=<host>:<port>".
"""
import argparse
import asyncio
import hashlib
import hmac
import json
import os
import plistlib
import socket
import struct
import sys
import time

from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305

N = int(
    "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B139B22514A08798E3404DD"
    "EF9519B3CD3A431B302B0A6DF25F14374FE1356D6D51C245E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7ED"
    "EE386BFB5A899FA5AE9F24117C4B1FE649286651ECE45B3DC2007CB8A163BF0598DA48361C55D39A69163FA8FD24CF5F"
    "83655D23DCA3AD961C62F356208552BB9ED529077096966D670C354E4ABC9804F1746C08CA18217C32905E462E36CE3B"
    "E39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9DE2BCBF6955817183995497CEA956AE515D2261898FA0510"
    "15728E5A8AAAC42DAD33170D04507A33A85521ABDF1CBA64ECFB850458DBEF0A8AEA71575D060C7DB3970F85A6E1E4C7"
    "ABF5AE8CDB0933D71E8C94E04A25619DCEE3D2261AD2EE6BF12FFA06D98A0864D87602733EC86A64521F2B18177B200C"
    "BBE117577A615D6C770988C0BAD946E208E24FA074E5AB3143DB5BFCE0FD108E4B82D120A93AD2CAFFFFFFFFFFFFFFFF", 16)
G = 5
SIZE = 384


def H(*parts):
    h = hashlib.sha512()
    for p in parts:
        h.update(p)
    return h.digest()


def to_bytes(n, pad=0):
    b = n.to_bytes(max(1, (n.bit_length() + 7) // 8), "big")
    return b.rjust(pad, b"\0") if pad else b


def hkdf(key, salt, info, length=32):
    prk = hmac.new(salt, key, hashlib.sha512).digest()
    out, block, i = b"", b"", 1
    while len(out) < length:
        block = hmac.new(prk, block + info + bytes([i]), hashlib.sha512).digest()
        out += block
        i += 1
    return out[:length]


def tlv_decode(data):
    items, i, last = {}, 0, None
    while i + 2 <= len(data):
        t, l = data[i], data[i + 1]
        v = data[i + 2:i + 2 + l]
        items[t] = items.get(t, b"") + v if t == last else v
        last = t
        i += 2 + l
    return items


def tlv_encode(items):
    out = b""
    for t, v in items:
        if not v:
            out += bytes([t, 0])
        for i in range(0, len(v), 255):
            piece = v[i:i + 255]
            out += bytes([t, len(piece)]) + piece
    return out


class Stats:
    def __init__(self):
        self.s = {"requests": [], "packets": 0, "first_markers": 0, "seq_gaps": 0, "rtp_gaps": 0,
                  "decrypt_failures": 0, "bad_frames": 0, "frames": 0, "syncs": 0, "first_syncs": 0,
                  "latency_frames": None, "timing_answers": 0, "timing_bad": 0, "resends": 0,
                  "flushes": 0, "volume_db": None, "metadata": 0, "artwork": 0, "progress": 0,
                  "feedback": 0, "format": None, "zero_crossings": 0, "peak": 0, "teardown": False}
        self.last_seq = None
        self.last_rtp = None
        self.last_sample = 0

    def dump(self):
        s = dict(self.s)
        if s["frames"]:
            s["tone_hz"] = round(s["zero_crossings"] / 2 / (s["frames"] / 44100.0), 1)
            s["seconds"] = round(s["frames"] / 44100.0, 2)
        return json.dumps(s, indent=1)


def decode_alac(payload, spf):
    # an uncompressed frame: see AlacFrame in src/core/AirPlay.cpp
    bits = int.from_bytes(payload, "big")
    total = len(payload) * 8
    pos = 0

    def read(n):
        nonlocal pos
        value = (bits >> (total - pos - n)) & ((1 << n) - 1)
        pos += n
        return value

    if read(3) != 1:
        return None
    read(4), read(12)
    has_size = read(1)
    read(2)
    if read(1) != 1:
        return None
    frames = read(32) if has_size else spf
    samples = []
    for _ in range(frames * 2):
        v = read(16)
        samples.append(v - 65536 if v >= 32768 else v)
    if read(3) != 7:
        return None
    return samples


class Receiver:
    def __init__(self, args):
        self.args = args
        self.stats = Stats()
        self.shk = None
        self.ct = 2
        self.spf = 352
        self.client_timing = None
        self.client_control = None
        self.client_host = None
        self.asked_resend = False

    # --- UDP endpoints
    def data_received(self, data, addr):
        st = self.stats.s
        if len(data) < 12 + 24:
            return
        header = data[:12]
        seq = struct.unpack(">H", header[2:4])[0]
        rtp = struct.unpack(">I", header[4:8])[0]
        if header[1] & 0x80:
            st["first_markers"] += 1
            self.stats.last_seq = None
            self.stats.last_rtp = None
        if self.stats.last_seq is not None and seq != (self.stats.last_seq + 1) & 0xFFFF:
            st["seq_gaps"] += 1
        if self.stats.last_rtp is not None and rtp != (self.stats.last_rtp + self.spf) & 0xFFFFFFFF:
            st["rtp_gaps"] += 1
        self.stats.last_seq, self.stats.last_rtp = seq, rtp
        nonce = b"\0" * 4 + data[-8:]
        try:
            plain = ChaCha20Poly1305(self.shk).decrypt(nonce, data[12:-8], header[4:12])
        except Exception:
            st["decrypt_failures"] += 1
            return
        st["packets"] += 1
        if self.ct == 2:
            samples = decode_alac(plain, self.spf)
        else:
            samples = list(struct.unpack(">%dh" % (len(plain) // 2), plain))
        if samples is None or len(samples) != self.spf * 2:
            st["bad_frames"] += 1
            return
        st["frames"] += self.spf
        for left in samples[0::2]:
            if (left >= 0) != (self.stats.last_sample >= 0):
                st["zero_crossings"] += 1
            self.stats.last_sample = left
            st["peak"] = max(st["peak"], abs(left))
        # once, ask for a packet again, as a receiver that missed one does
        if st["packets"] == 50 and self.client_control and not self.asked_resend:
            self.asked_resend = True
            self.control.sendto(struct.pack(">BBHHH", 0x80, 0xD5, 1, (seq - 5) & 0xFFFF, 2),
                                (self.client_host, self.client_control))

    def control_received(self, data, addr):
        st = self.stats.s
        if len(data) >= 20 and data[1] & 0x7F == 0x54:
            st["syncs"] += 1
            if data[0] & 0x10:
                st["first_syncs"] += 1
            now_less = struct.unpack(">I", data[4:8])[0]
            now = struct.unpack(">I", data[16:20])[0]
            st["latency_frames"] = (now - now_less) & 0xFFFFFFFF
        elif len(data) > 4 and data[1] == 0xD6:
            st["resends"] += 1

    def timing_received(self, data, addr):
        st = self.stats.s
        if len(data) == 32 and data[1] == 0xD3 and data[8:16] == self.timing_sent:
            st["timing_answers"] += 1
        else:
            st["timing_bad"] += 1

    async def ask_time(self):
        while True:
            if self.client_timing:
                self.timing_sent = struct.pack(">Q", int(time.time() * (1 << 32)))
                packet = struct.pack(">BBHI", 0x80, 0xD2, 7, 0) + b"\0" * 16 + self.timing_sent
                self.timing.sendto(packet, (self.client_host, self.client_timing))
            await asyncio.sleep(1)

    # --- RTSP
    async def handle(self, reader, writer):
        self.client_host = writer.get_extra_info("peername")[0]
        keys = None
        counters = [0, 0]
        buffered = b""
        st = self.stats.s

        async def read_plain():
            nonlocal buffered
            if keys is None:
                chunk = await reader.read(65536)
                if not chunk:
                    raise ConnectionError
                return chunk
            while True:
                if len(buffered) >= 2:
                    n = struct.unpack("<H", buffered[:2])[0]
                    if len(buffered) >= 2 + n + 16:
                        nonce = b"\0" * 4 + struct.pack("<Q", counters[0])
                        counters[0] += 1
                        plain = ChaCha20Poly1305(keys[0]).decrypt(nonce, buffered[2:2 + n + 16], buffered[:2])
                        buffered = buffered[2 + n + 16:]
                        return plain
                chunk = await reader.read(65536)
                if not chunk:
                    raise ConnectionError
                buffered += chunk

        def send(data):
            if keys is None:
                writer.write(data)
                return
            out = b""
            for i in range(0, len(data), 1024):
                block = data[i:i + 1024]
                aad = struct.pack("<H", len(block))
                nonce = b"\0" * 4 + struct.pack("<Q", counters[1])
                counters[1] += 1
                out += aad + ChaCha20Poly1305(keys[1]).encrypt(nonce, block, aad)
            writer.write(out)

        def respond(cseq, status=200, body=b"", ctype=None, reason="OK"):
            head = "RTSP/1.0 %d %s\r\nCSeq: %s\r\nServer: AirTunes/366.0\r\n" % (status, reason, cseq)
            if ctype:
                head += "Content-Type: %s\r\n" % ctype
            head += "Content-Length: %d\r\n\r\n" % len(body)
            send(head.encode() + body)

        text = b""
        srp = {}
        try:
            while True:
                while b"\r\n\r\n" not in text:
                    text += await read_plain()
                head, rest = text.split(b"\r\n\r\n", 1)
                lines = head.decode().split("\r\n")
                method, uri, _ = lines[0].split(" ", 2)
                headers = {}
                for line in lines[1:]:
                    k, _, v = line.partition(":")
                    headers[k.strip().lower()] = v.strip()
                length = int(headers.get("content-length", 0))
                while len(rest) < length:
                    rest += await read_plain()
                body, text = rest[:length], rest[length:]
                cseq = headers.get("cseq", "0")
                st["requests"].append(method if method != "POST" else uri)

                if method == "POST" and uri == "/pair-setup":
                    items = tlv_decode(body)
                    state = items.get(6, b"\0")[0]
                    if state == 1:
                        assert items.get(0) == b"\0" and items.get(19) == b"\x10", "not a transient M1"
                        salt = os.urandom(16)
                        x = int.from_bytes(H(salt, H(b"Pair-Setup:3939")), "big")
                        v = pow(G, x, N)
                        b = int.from_bytes(os.urandom(32), "big")
                        k = int.from_bytes(H(to_bytes(N), to_bytes(G, SIZE)), "big")
                        B = (k * v + pow(G, b, N)) % N
                        srp = {"salt": salt, "v": v, "b": b, "B": B}
                        respond(cseq, body=tlv_encode([(6, b"\x02"), (2, salt), (3, to_bytes(B, SIZE))]),
                                ctype="application/octet-stream")
                    elif state == 3:
                        A = int.from_bytes(items[3], "big")
                        B = srp["B"]
                        u = int.from_bytes(H(to_bytes(A, SIZE), to_bytes(B, SIZE)), "big")
                        S = pow(A * pow(srp["v"], u, N) % N, srp["b"], N)
                        K = H(to_bytes(S))
                        hN, hg = H(to_bytes(N)), H(to_bytes(G))
                        xor = bytes(a ^ c for a, c in zip(hN, hg))
                        M1 = H(xor, H(b"Pair-Setup"), srp["salt"], to_bytes(A), to_bytes(B), K)
                        if M1 != items[4]:
                            print("pair-setup: the sender's proof is wrong", file=sys.stderr)
                            respond(cseq, body=tlv_encode([(6, b"\x04"), (7, b"\x02")]),
                                    ctype="application/octet-stream")
                            continue
                        M2 = H(to_bytes(A), M1, K)
                        respond(cseq, body=tlv_encode([(6, b"\x04"), (4, M2)]), ctype="application/octet-stream")
                        await writer.drain()
                        keys = (hkdf(K, b"Control-Salt", b"Control-Write-Encryption-Key"),
                                hkdf(K, b"Control-Salt", b"Control-Read-Encryption-Key"))
                        st["paired"] = True
                    continue
                if keys is None:
                    respond(cseq, 470, reason="Connection Authorization Required")
                    continue
                if method == "SETUP":
                    request = plistlib.loads(body)
                    if "streams" in request:
                        stream = request["streams"][0]
                        self.shk = bytes(stream["shk"])
                        self.ct = stream["ct"]
                        self.spf = stream["spf"]
                        self.client_control = stream["controlPort"]
                        st["format"] = {"ct": stream["ct"], "audioFormat": stream["audioFormat"],
                                        "spf": stream["spf"], "sr": stream["sr"], "type": stream["type"]}
                        answer = {"streams": [{"type": 96, "dataPort": self.data_port,
                                               "controlPort": self.control_port, "streamID": 1}]}
                    else:
                        assert request["timingProtocol"] == "NTP"
                        self.client_timing = request["timingPort"]
                        answer = {"eventPort": 0, "timingPort": self.timing_port}
                    respond(cseq, body=plistlib.dumps(answer, fmt=plistlib.FMT_BINARY),
                            ctype="application/x-apple-binary-plist")
                elif method == "SET_PARAMETER":
                    ctype = headers.get("content-type", "")
                    if ctype == "text/parameters" and body.startswith(b"volume:"):
                        st["volume_db"] = float(body.split(b":")[1])
                    elif ctype == "text/parameters" and body.startswith(b"progress:"):
                        st["progress"] += 1
                    elif ctype == "application/x-dmap-tagged":
                        st["metadata"] += 1
                    elif ctype.startswith("image/"):
                        st["artwork"] += 1
                    respond(cseq)
                elif method == "GET_PARAMETER":
                    respond(cseq, body=b"volume: -20.000000\r\n", ctype="text/parameters")
                elif method == "FLUSH":
                    st["flushes"] += 1
                    respond(cseq)
                elif method == "POST" and uri == "/feedback":
                    st["feedback"] += 1
                    respond(cseq)
                elif method == "TEARDOWN":
                    st["teardown"] = True
                    respond(cseq)
                    await writer.drain()
                    print(self.stats.dump(), flush=True)
                    if self.args.once:
                        os._exit(0)
                else:
                    respond(cseq)
                await writer.drain()
        except (ConnectionError, asyncio.IncompleteReadError):
            pass
        except Exception as e:
            print("receiver error:", repr(e), file=sys.stderr)
        finally:
            writer.close()

    async def run(self):
        loop = asyncio.get_running_loop()
        me = self

        class Proto(asyncio.DatagramProtocol):
            def __init__(self, fn):
                self.fn = fn

            def datagram_received(self, data, addr):
                self.fn(data, addr)

        self.data, _ = await loop.create_datagram_endpoint(lambda: Proto(me.data_received), local_addr=("0.0.0.0", 0))
        self.control, _ = await loop.create_datagram_endpoint(lambda: Proto(me.control_received), local_addr=("0.0.0.0", 0))
        self.timing, _ = await loop.create_datagram_endpoint(lambda: Proto(me.timing_received), local_addr=("0.0.0.0", 0))
        self.data_port = self.data.get_extra_info("sockname")[1]
        self.control_port = self.control.get_extra_info("sockname")[1]
        self.timing_port = self.timing.get_extra_info("sockname")[1]
        server = await asyncio.start_server(self.handle, "0.0.0.0", self.args.port)
        print("fake AirPlay receiver on port %d" % self.args.port, flush=True)
        asyncio.ensure_future(self.ask_time())
        async with server:
            await server.serve_forever()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=7000)
    parser.add_argument("--once", action="store_true", help="exit after the first TEARDOWN")
    args = parser.parse_args()
    receiver = Receiver(args)
    try:
        asyncio.run(receiver.run())
    except KeyboardInterrupt:
        print(receiver.stats.dump())


if __name__ == "__main__":
    main()
