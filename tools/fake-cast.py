#!/usr/bin/env python3
"""A stand-in Google Cast device for testing Amp's Cast output without a speaker.

TLS on --port (a self-signed certificate made at start), CASTV2 framing, the receiver
(GET_STATUS, LAUNCH of the Default Media Receiver, STOP, SET_VOLUME) and the media app
(LOAD, which fetches the first bytes of the URL to check the media server serves it, PLAY,
PAUSE, SEEK, STOP, GET_STATUS). It plays songs on a clock, --speed times faster than real
time, and reports IDLE/FINISHED at their end. Every message is logged; on Ctrl-C (or with
--once when the app is stopped) it prints a JSON summary.

    python3 tools/fake-cast.py [--port 8009] [--speed 1] [--fail-type audio/x-ms-wma]

Needs python3-cryptography. Not advertised over mDNS: point Amp at it with
AMP_SPEAKERS_EXTRA="cast:Fake Cast=<host>:<port>".
"""
import argparse
import asyncio
import datetime
import json
import os
import ssl
import struct
import sys
import tempfile
import time
import urllib.request

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa
from cryptography.x509.oid import NameOID

CONNECTION = "urn:x-cast:com.google.cast.tp.connection"
HEARTBEAT = "urn:x-cast:com.google.cast.tp.heartbeat"
RECEIVER = "urn:x-cast:com.google.cast.receiver"
MEDIA = "urn:x-cast:com.google.cast.media"
APP = "CC1AD845"


def varint(n):
    out = b""
    while n >= 0x80:
        out += bytes([(n & 0x7F) | 0x80])
        n >>= 7
    return out + bytes([n])


def encode(source, dest, ns, payload):
    def s(field, value):
        value = value.encode()
        return varint(field << 3 | 2) + varint(len(value)) + value
    return b"\x08\x00" + s(2, source) + s(3, dest) + s(4, ns) + b"\x28\x00" + s(6, payload)


def decode(data):
    i, out = 0, {}
    while i < len(data):
        key, shift = 0, 0
        while True:
            b = data[i]; i += 1
            key |= (b & 0x7F) << shift; shift += 7
            if not b & 0x80:
                break
        field, kind = key >> 3, key & 7
        if kind == 0:
            while data[i] & 0x80:
                i += 1
            i += 1
        elif kind == 2:
            length, shift = 0, 0
            while True:
                b = data[i]; i += 1
                length |= (b & 0x7F) << shift; shift += 7
                if not b & 0x80:
                    break
            out[field] = data[i:i + length].decode()
            i += length
    return out.get(2, ""), out.get(3, ""), out.get(4, ""), out.get(6, "")


def make_certificate():
    key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "fake-cast")])
    now = datetime.datetime.now(datetime.timezone.utc)
    cert = (x509.CertificateBuilder().subject_name(name).issuer_name(name).public_key(key.public_key())
            .serial_number(1).not_valid_before(now - datetime.timedelta(days=1))
            .not_valid_after(now + datetime.timedelta(days=30)).sign(key, hashes.SHA256()))
    folder = tempfile.mkdtemp()
    with open(os.path.join(folder, "cert.pem"), "wb") as f:
        f.write(cert.public_bytes(serialization.Encoding.PEM))
    with open(os.path.join(folder, "key.pem"), "wb") as f:
        f.write(key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.TraditionalOpenSSL,
                                  serialization.NoEncryption()))
    return os.path.join(folder, "cert.pem"), os.path.join(folder, "key.pem")


class Device:
    def __init__(self, args):
        self.args = args
        self.volume = 0.3
        self.app = None
        self.session = 0
        self.media = None       # {"id", "url", "type", "duration", "state", "base", "at", "idle"}
        self.writers = []
        self.summary = {"loads": [], "fetches": [], "commands": [], "volumes": [], "finished": 0,
                        "pings_answered": 0, "launches": 0, "stops": 0}

    def position(self):
        m = self.media
        if not m:
            return 0
        if m["state"] == "PLAYING":
            return min(m["duration"], m["base"] + (time.time() - m["at"]) * self.args.speed)
        return m["base"]

    def receiver_status(self, request_id=0):
        apps = []
        if self.app:
            apps = [{"appId": APP, "displayName": "Default Media Receiver", "sessionId": "session-%d" % self.session,
                     "transportId": "transport-%d" % self.session, "namespaces": [{"name": MEDIA}]}]
        return {"type": "RECEIVER_STATUS", "requestId": request_id,
                "status": {"applications": apps, "volume": {"level": self.volume, "muted": False}}}

    def media_status(self, request_id=0):
        m = self.media
        status = []
        if m:
            entry = {"mediaSessionId": m["id"], "playerState": m["state"], "currentTime": self.position(),
                     "media": {"contentId": m["url"], "contentType": m["type"], "duration": m["duration"]}}
            if m["state"] == "IDLE":
                entry["idleReason"] = m["idle"]
            status.append(entry)
        return {"type": "MEDIA_STATUS", "requestId": request_id, "status": status}

    def send(self, writer, source, dest, ns, payload):
        body = encode(source, dest, ns, json.dumps(payload))
        writer.write(struct.pack(">I", len(body)) + body)

    def broadcast(self, ns, payload, source):
        for writer, dest in list(self.writers):
            try:
                self.send(writer, source, dest, ns, payload)
            except Exception:
                pass

    def fetch(self, url):
        request = urllib.request.Request(url, headers={"Range": "bytes=0-1023"})
        try:
            with urllib.request.urlopen(request, timeout=5) as answer:
                data = answer.read()
                return {"status": answer.status, "type": answer.headers.get("Content-Type"), "bytes": len(data)}
        except Exception as e:
            return {"error": str(e)}

    async def clock(self):
        while True:
            await asyncio.sleep(0.2)
            m = self.media
            if m and m["state"] == "PLAYING" and self.position() >= m["duration"]:
                m["base"], m["state"], m["idle"] = m["duration"], "IDLE", "FINISHED"
                self.summary["finished"] += 1
                print("finished", m["url"], flush=True)
                self.broadcast(MEDIA, self.media_status(), "transport-%d" % self.session)

    async def handle(self, reader, writer):
        peer = writer.get_extra_info("peername")
        print("connection from", peer, flush=True)
        entry = None
        try:
            while True:
                size = struct.unpack(">I", await reader.readexactly(4))[0]
                source, dest, ns, payload = decode(await reader.readexactly(size))
                message = json.loads(payload) if payload else {}
                kind = message.get("type")
                rid = message.get("requestId", 0)
                if ns != HEARTBEAT:
                    print("<", dest, kind, payload[:200], flush=True)
                if ns == HEARTBEAT:
                    if kind == "PING":
                        self.summary["pings_answered"] += 1
                        self.send(writer, dest, source, HEARTBEAT, {"type": "PONG"})
                elif ns == CONNECTION:
                    if kind == "CONNECT" and entry is None:
                        entry = (writer, source)
                        self.writers.append(entry)
                elif ns == RECEIVER:
                    if kind == "GET_STATUS":
                        self.send(writer, "receiver-0", source, RECEIVER, self.receiver_status(rid))
                    elif kind == "LAUNCH":
                        self.summary["launches"] += 1
                        self.app, self.session, self.media = APP, self.session + 1, None
                        await asyncio.sleep(0.3)
                        self.send(writer, "receiver-0", source, RECEIVER, self.receiver_status(rid))
                    elif kind == "SET_VOLUME":
                        self.volume = message["volume"]["level"]
                        self.summary["volumes"].append(round(self.volume, 3))
                        self.broadcast(RECEIVER, self.receiver_status(), "receiver-0")
                        self.send(writer, "receiver-0", source, RECEIVER, self.receiver_status(rid))
                    elif kind == "STOP":
                        self.summary["stops"] += 1
                        self.app, self.media = None, None
                        self.send(writer, "transport-%d" % self.session, source, CONNECTION, {"type": "CLOSE"})
                        self.send(writer, "receiver-0", source, RECEIVER, self.receiver_status(rid))
                        if self.args.once:
                            print(json.dumps(self.summary, indent=1), flush=True)
                            os._exit(0)
                elif ns == MEDIA:
                    t = "transport-%d" % self.session
                    if kind == "GET_STATUS":
                        self.send(writer, t, source, MEDIA, self.media_status(rid))
                    elif kind == "LOAD":
                        media = message["media"]
                        result = await asyncio.get_running_loop().run_in_executor(None, self.fetch, media["contentId"])
                        self.summary["fetches"].append(result)
                        self.summary["loads"].append({"type": media.get("contentType"),
                                                      "title": media.get("metadata", {}).get("title"),
                                                      "art": bool(media.get("metadata", {}).get("images")),
                                                      "start": message.get("currentTime", 0),
                                                      "autoplay": message.get("autoplay", True)})
                        if "error" in result or media.get("contentType") == self.args.fail_type:
                            self.send(writer, t, source, MEDIA, {"type": "LOAD_FAILED", "requestId": rid})
                            continue
                        mid = (self.media["id"] + 1) if self.media else 1
                        # as a Chromecast Audio does: the LOAD is answered with no media at all
                        # (after an unasked one), the new session shows up IDLE a moment later,
                        # then BUFFERING, then it plays
                        self.media = None
                        self.send(writer, t, source, MEDIA, {"type": "MEDIA_STATUS", "status": [], "requestId": 0})
                        self.send(writer, t, source, MEDIA, {"type": "MEDIA_STATUS", "status": [], "requestId": rid})
                        await writer.drain()
                        await asyncio.sleep(0.2)
                        self.media = {"id": mid, "url": media["contentId"], "type": media.get("contentType"),
                                      "duration": media.get("duration") or 30.0, "state": "IDLE",
                                      "base": float(message.get("currentTime", 0)), "at": time.time(), "idle": ""}
                        self.broadcast(MEDIA, self.media_status(), t)
                        await asyncio.sleep(0.2)
                        self.media["state"] = "BUFFERING"
                        self.broadcast(MEDIA, self.media_status(), t)
                        await asyncio.sleep(0.3)
                        self.media["state"] = "PLAYING" if message.get("autoplay", True) else "PAUSED"
                        self.media["at"] = time.time()
                        self.broadcast(MEDIA, self.media_status(), t)
                    elif kind in ("PLAY", "PAUSE", "SEEK", "STOP") and self.media:
                        self.summary["commands"].append(kind)
                        m = self.media
                        m["base"], m["at"] = self.position(), time.time()
                        if kind == "PLAY":
                            m["state"] = "PLAYING"
                        elif kind == "PAUSE":
                            m["state"] = "PAUSED"
                        elif kind == "SEEK":
                            m["base"] = float(message.get("currentTime", 0))
                        elif kind == "STOP":
                            m["state"], m["idle"] = "IDLE", "CANCELLED"
                        self.broadcast(MEDIA, self.media_status(), t)
                        self.send(writer, t, source, MEDIA, self.media_status(rid))
                await writer.drain()
        except (asyncio.IncompleteReadError, ConnectionError):
            pass
        finally:
            if entry in self.writers:
                self.writers.remove(entry)
            print("closed", peer, flush=True)

    async def run(self):
        cert, key = make_certificate()
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(cert, key)
        server = await asyncio.start_server(self.handle, "0.0.0.0", self.args.port, ssl=context)
        print("fake Cast device on port %d" % self.args.port, flush=True)
        asyncio.ensure_future(self.clock())
        async with server:
            await server.serve_forever()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=8009)
    parser.add_argument("--speed", type=float, default=1.0)
    parser.add_argument("--fail-type", default="")
    parser.add_argument("--once", action="store_true")
    args = parser.parse_args()
    device = Device(args)
    try:
        asyncio.run(device.run())
    except KeyboardInterrupt:
        print(json.dumps(device.summary, indent=1))


if __name__ == "__main__":
    main()
