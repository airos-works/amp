# Round Player and Amp Remote

Amp opens Round Player automatically on a Waveshare WS070Round. On other
desktop displays, click **Round Player** in the bottom bar or press
**Command+D** (usually Alt+D on a PC keyboard). This uses the largest centred
square that fits the screen. Press Escape or choose **Remote → Desktop** to
return to the library. The desktop retains its size, selection and queue.
MobileShell keeps its own touch presentation.

Tap play to start the queue, or the library in album order if the queue is
empty. Tap or drag on the bar to seek. Previous restarts a song after three
seconds. Tap it again to go back. Choose **Remote → Rescan** to scan the
configured library folders again, for example after mounting a music share.
Add folders in the desktop's Settings window.

## Play on another Amp

1. On the receiving Amp, choose **This Computer** as the output. In Round Player,
   tap **Remote → Start sharing**. Note the player name and address.
2. In the sending Amp, open the output picker beside the volume slider. Select
   the player marked **Amp**. A playing or paused song moves to the receiver
   at its current position. You can also select the player before starting a song.
3. Choose songs as usual on the sender. Keep it running so the receiver can
   fetch audio and cover art. The receiver needs no access to the sender's
   library folders. Incoming songs stay out of its library.
4. Use either player to pause, resume, seek, skip or change volume. The sender
   owns the queue, shuffle and repeat. Choose **This Computer** on the sender
   to bring playback back. Playing a library song on the receiver takes over
   from the incoming stream.

Both players need a version of Amp with network playback. If the receiver
doesn't appear, reopen the picker and check that the devices can exchange
IPv4 broadcasts. The receiver uses UDP and TCP port 8790. It also connects
back to a temporary TCP port on the sender to read the selected track.

## Browse the receiver's library

With sharing on, open the numeric HTTP address shown in **Remote** in a
browser on the same network. Tap **Done** on the player to see the music again.
The browser shows the current song, position and volume. Search for a title,
artist or album, tap a song to play from that point in library order, or use
**Play next** to insert it into the receiver's own queue. Audio plays on Amp's
selected output.

**Use a trusted private network.** Anyone on a directly connected IPv4 subnet
can see the library, control playback and send songs without a PIN. Connections
from other networks are refused. HTTP is unencrypted. Sharing starts off,
continues when you return to the desktop and ends when you quit Amp.
**Remote → Stop sharing** closes the service and stops incoming playback.

## Amp Remote protocol v1

This protocol is independent of Apple Home Sharing. Amp serves the browser
controller at `GET /` on TCP port 8790. It requires no external assets.
Use the address on the player directly or discover players via UDP.

### Discovery

Send the ASCII bytes `AMP/1 DISCOVER` without a newline to broadcast port 8790.
Each available player replies to the sending socket with a UTF-8 JSON object
like `{"service":"amp","version":1,"name":"Living Room","port":8790,"instance":"aabbccddeeff00112233445566778899","stream":1}`.
Use the source IPv4 address of the datagram. The random instance ID lasts
until Amp exits. Ignore your own instance and duplicate replies. A value of
1 for `stream` indicates support for Amp playback.

```python
import json, socket, time

with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
    client.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    client.sendto(b"AMP/1 DISCOVER", ("255.255.255.255", 8790))
    end = time.monotonic() + 2
    while time.monotonic() < end:
        client.settimeout(max(0.001, end - time.monotonic()))
        try:
            data, (host, _) = client.recvfrom(2048)
        except socket.timeout:
            break
        player = json.loads(data)
        if player.get("service") == "amp" and player.get("version") == 1:
            print(player["name"], f'http://{host}:{player["port"]}')
```

### HTTP

Send `X-Amp-Remote: 1` on every API request. Use the receiver's numeric
IPv4 address and port as the HTTP host. Browser requests must be same-origin.
Read responses use UTF-8 JSON. Commands use POST with an empty body.
A 202 response means Amp queued the operation.
Read state again to observe the result. The browser polls roughly once per second.

| Request | Result |
| --- | --- |
| `GET /v1/state` | `state` (playing, paused, stopped), `track` (object or null), `positionMs`, `durationMs`, `volume` (0–1), `count` (indexed tracks) |
| `GET /v1/tracks?q=words&offset=0` | `total`, `offset`, `tracks`. Up to 100 tracks in library order. Both parameters are optional. URL-encode the search text, up to 256 UTF-8 bytes. |
| `POST /v1/play/{id}` | Play the library starting at that song |
| `POST /v1/queue/{id}` | Insert the song next, or play it if the queue is empty |
| `POST /v1/play` or `POST /v1/pause` | Resume or pause. Repeating a command keeps the requested state. |
| `POST /v1/next`, `POST /v1/previous`, `POST /v1/stop` | Same behaviour as the local player |
| `POST /v1/seek/{ms}` | Absolute position in milliseconds, from zero through duration |
| `POST /v1/volume/{percent}` | Set output volume to an integer from 0 to 100 |

Each track carries `id`, `title`, `artist`, `album`, `number`, `disc` and
`durationMs`. IDs are local to the player's library. The control service
never returns song files. Refresh search results when a scan finishes.

### Sending a track

Check that `GET /v1/state` returns the discovered `instance` and
`receiving: true`. Send `POST /v1/stream` with an `X-Amp-Stream` header
containing compact ASCII JSON. Escape non-ASCII text. Keep the entire HTTP
request within 8192 bytes.

```json
{"id":"0123456789abcdef0123456789abcdef","port":41012,"audio":"/amp/0011223344556677/1.flac","art":"","size":12451900,"title":"First Light","artist":"Example","album":"Morning","duration":183000,"start":0,"play":true}
```

Each song gets a fresh ID of 32 lowercase hex digits. Times are milliseconds
and size is in bytes. Amp derives the sender's IPv4 address from the connection.
The audio and optional art links use `/amp/<16 lowercase hex digits>/<number>`
with an optional file extension. Amp requests audio using HTTP byte ranges
and expects 206 responses. The sender limits these links to the selected
receiver and retires them when the song changes or the session ends.

Poll state until `stream` matches the song ID. The incoming track has
library ID -1. Include `X-Amp-Current` with the song ID on transport commands
to avoid acting on a replacement song. A nonempty `request` reports
`next`, `previous`, `finished` or `failed`. Process it once for that ID.
If the stream ID changes, release the old song without stopping the new one.

Invalid parameters return 400, missing client headers or disallowed origins
403, missing songs or routes 404, a changed stream or busy output 409 and
unavailable command delivery 503.
