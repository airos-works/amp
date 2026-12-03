# Playing on network speakers: AirPlay 2 and Google Cast

Besides Sonos rooms (`SONOS.md`), the output list offers AirPlay 2 receivers (HomePods, Apple
TVs, Macs, AirPlay speakers of other makes) and Google Cast devices (Chromecasts, Google and
Nest speakers, TVs with Chromecast built in). They behave as a Sonos room does: one at a
time, Amp keeps the queue, the song moves over from where it was and back again, the volume
slider sets the device's volume.

## The list

- The search runs in the background: once when Amp starts and again each time the list
  opens. The list shows what the last search found at once and changes in place when the new
  one answers, so a speaker that has appeared is added and one that has gone is removed while
  the list is open. "Looking for speakers…" with a spinner shows only while the list is still
  empty.
- Two searches run side by side: Sonos (SSDP and the household's zone topology) and mDNS
  (`_airplay._tcp` and `_googlecast._tcp`). Each one's result replaces only its own part of
  the list, so a slow or failing one does not hide the other's speakers.
- Each entry shows the kind of device on the right in grey: "Sonos", the model for Apple and
  Google devices ("HomePod mini", "Apple TV", "Chromecast Audio"), else the protocol.
- The device in use stays listed (with its check mark) even if a search misses it.

### One entry per speaker

Many speakers answer more than one protocol. `speakers::Merge` (core/Speakers) keeps one:

- **Sonos first.** A Sonos speaker also advertises AirPlay 2. Its AirPlay entry is dropped
  when its address is a Sonos room's, or when its AirPlay `deviceid` (the speaker's MAC
  address) is the one in a room's `RINCON_<MAC>01400` id (a bonded set, whose AirPlay
  receiver may sit on another member). If the Sonos search finds nothing, the Sonos speakers
  are still listed, through AirPlay.
- **Cast before AirPlay.** A device offering both (some TVs and speakers) is listed through
  Cast, which fetches the songs itself and follows pause and volume from elsewhere.
- **Once per device.** A Mac answering on two addresses (Ethernet and Wi-Fi) is listed once.
- AirPlay receivers that cannot take audio (feature bit 9 clear) and Cast devices without
  audio out (`ca` bit 4 clear) are left out, and so are AirPlay receivers whose status
  `flags` ask for a PIN (0x8), a password (0x80) or pairing for good (0x200): they turn
  transient pairing away (`470 Connection Authorization Required` from an Apple TV, `403`
  from a Mac whose AirPlay is set to its Home's people), so they could only fail.

## AirPlay 2 (core/AirPlay, player/AirPlayOutput)

An AirPlay receiver does not fetch songs: Amp decodes them (`player/StereoSource`, the
decoder MiniDisc writing uses, resampling to 44.1 kHz 16-bit stereo) and streams the sound
about a second ahead of when it is heard.

- Pairing: transient pair-setup (no PIN), SRP-6a over the RFC 5054 3072-bit group with
  SHA-512, user `Pair-Setup`, password `3939` (`core/Crypto`, on OpenSSL's libcrypto). The
  RTSP connection is then encrypted with ChaCha20-Poly1305 using HKDF-SHA512 keys
  (`Control-Salt`, `Control-Write/Read-Encryption-Key`).
- Session: two binary-plist SETUPs (`core/Plist`): the session with NTP timing, then a
  realtime audio stream (type 96, ALAC, 44.1 kHz, 352 frames a packet) with a random
  32-byte key. Then RECORD.
- The event channel: the session SETUP answers with an `eventPort`; Amp connects to it and
  seals it with keys of its own (`Events-Salt`, `Events-Read/Write-Encryption-Key`),
  acknowledging whatever the receiver sends there. A HomePod does without it, but a Sonos
  speaker never answers RECORD until it is open.
- Audio: uncompressed ALAC frames, each sealed with ChaCha20-Poly1305 under the stream key,
  sent over UDP with RTP headers; sync packets every second to the control port; the
  receiver's NTP timing requests are answered; packets it asks for again are resent from a
  backlog.
- Volume: `SET_PARAMETER volume` in dB (-30 to 0, -144 muted); the receiver's own volume is
  read when connecting (`GET_PARAMETER`), so Amp does not change it unasked.
- Song title, artist, album and progress go as DMAP and `progress:` parameters, so the
  receiver's display (an Apple TV, a HomePod in the Home app) shows them.
- A song read to its end is reported finished at once and the next is queued straight
  after it, so songs follow without a gap. Pause flushes the stream and remembers what was
  heard; play and seek reopen the song there.
- `POST /feedback` every two seconds keeps the session alive.

### Known limits

- Pausing or changing the volume on the receiver itself is not followed (AirPlay's realtime
  stream has no status to look at).
- The song is reported finished when the last of it has been sent, a second before it is
  heard, so the display moves to the next song a second early.
- A receiver that requires a PIN, a password or pairing for good (an Apple TV or a Mac
  whose AirPlay access is limited to its Home's people) cannot be used and is not listed:
  only transient pairing is implemented. Setting the receiver's AirPlay access to "Anyone on
  the same network" lets Amp use it.

## Google Cast (core/Cast, player/CastOutput)

A Cast device fetches songs from Amp's media server, as a Sonos room does.

- CASTV2: TLS to port 8009 (the device's certificate is not checked), messages as
  length-prefixed protobuf `CastMessage`s with JSON payloads. Namespaces: connection,
  heartbeat (PING every 5 s), receiver (LAUNCH, GET_STATUS, SET_VOLUME, STOP) and media
  (LOAD, PLAY, PAUSE, SEEK, STOP, GET_STATUS).
- Amp launches the Default Media Receiver (`CC1AD845`), or joins it if it already runs, and
  loads each song's URL with its title, artist, album and cover. A Chromecast Audio answers
  the LOAD with an empty media status and names the new media session a moment later (IDLE,
  then BUFFERING, then PLAYING): `Client::Load` waits for that session (10 s at most) and
  drops the statuses that came before it, which would otherwise read as the song stopping.
- Songs in formats Cast devices cannot play (Apple Lossless, AIFF, WMA and the rest) go over
  as WAV copies, converted before the song loads, in the system's temporary folder (`amp-cast-<pid>-<n>.wav`),
  deleted when the next song loads and when the connection ends.
- The media status is read every second: the position, pause and play from elsewhere (the
  Google Home app, a TV remote), the end of a song (`idleReason: FINISHED`), a song the
  device could not play (`ERROR`, skipped). Another sender taking over (`CANCELLED`,
  `INTERRUPTED`, another app or another song) ends the connection and the song plays on here.
  The volume follows changes made elsewhere.
- Leaving the device on purpose (choosing This Computer, quitting) stops the media app Amp
  started there; a device that went away is not told.

## The common part (player/RemoteOutput)

`RemoteOutput` is the interface `Player` drives: `Connect`, `Load`, `Play`, `Pause`, `Stop`,
`Seek`, `SetVolume`, `Release`, and the events it posts as `kMsgRemoteEvent` (ready, failed,
loaded, transport, volume, error). `RemoteOutput::Create` picks `SonosOutput`,
`AirPlayOutput` or `CastOutput` by the device's kind; the media server is started only for
the ones that fetch songs. `RemoteOutput::StartDiscovery` runs the two searches and posts
`kMsgSpeakersFound` for each.

## Testing

- `make speakertool` (or compile `tools/speakertool.cpp` with `src/core` on any system with
  libcurl and OpenSSL):
  - `speakertool list` shows the merged list, `speakertool list --all` every mDNS answer.
  - `speakertool airplay <host[:port]> [seconds] [volume 0-100] [file.wav]` pairs, streams a
    quiet tone (or the WAV), pauses and resumes once, and puts the volume back.
  - `speakertool cast <host[:port]> <file> [seconds] [volume 0-100]` launches the media app
    and plays the file from a `MediaServer`, with a pause, seek and resume, and puts the
    volume back.
- Fake devices, in Python 3, so no speaker plays anything:
  - `tools/fake-airplay.py [--port 7000] [--once]` pairs (an SRP server), decrypts the RTSP
    and the audio, decodes the ALAC frames, answers timing and asks for resends, and prints
    what it saw as JSON at each TEARDOWN: requests, packets, sequence and timestamp gaps,
    decrypt failures, the stream format, the volume, the tone's frequency.
  - `tools/fake-cast.py [--port 8009] [--speed 1] [--fail-type audio/flac] [--once]` (needs
    the `cryptography` module for its certificate) launches, fetches each LOAD's URL,
    plays it on a simulated clock and reports FINISHED, PAUSE, SEEK and the volume.
- `AMP_SPEAKERS_EXTRA="airplay:Name=host:port;cast:Name=host:port"` adds devices the search
  does not find, such as the fakes running on another machine; they show as "AirPlay (test)"
  and "Cast (test)". `AMP_SONOS_EXTRA` still adds Sonos rooms.
- `AMP_AIRPLAY_LATENCY_MS` sets the stream's latency (default 1000);
  `AMP_AIRPLAY_FORMAT=pcm` sends raw PCM instead of ALAC, for receivers that refuse ALAC.
- `AMP_AIRPLAY_DEBUG=1` prints each RTSP request and its answer (the SETUP answers' keys
  too), `AMP_CAST_DEBUG=1` each message from a Cast device (heartbeats aside), on stderr.
- `fake-cast.py` answers a LOAD the way a Chromecast Audio does (an empty status first);
  `fake-airplay.py` does not need the event channel.
- `make check` covers the mDNS parsing (name compression, a service whose address is the answer's sender), the
  merging rules on the owner's household, binary plists, ChaCha20-Poly1305 (RFC 8439),
  HKDF, the SRP group, TLV8, the ALAC frame layout, the volume mapping and the Cast framing.
- Tested on air/OS (the workstation) against both fakes, from the real list, and then on the
  owner's devices (2026-12-04), in Amp: a HomePod mini (FLAC, MP3 at 48 kHz and ALAC one
  after another without a gap, pause and resume, its own volume kept), a Chromecast Audio
  (ALAC as WAV, FLAC, MP3, pause and resume, the volume from Amp's slider, its app closed on
  quitting) and a Sonos room through Sonos as before; with `speakertool`, a Sonos Amp over
  AirPlay (it went to its AirPlay source and played). The Apple TV and the Macs turn
  transient pairing away and are not listed.
