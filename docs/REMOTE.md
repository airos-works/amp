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

## Connect a phone or computer

1. Choose **Remote → Start sharing** on the player.
2. On the same network, open the displayed HTTP address in a browser.
3. Enter the 12-character access code. Spaces and case don't matter in the browser.
4. Tap **Done** on the player. You can reopen **Remote** to see the code again.

The browser shows the current song, position and volume. Search for a title,
artist or album, tap a song to play from that point in library order, or use
**Play next** to insert it after the current song. Audio plays on Amp's selected
output. The remote only has access to metadata and playback controls.

**Use a trusted private network.** The service listens on all IPv4 interfaces.
HTTP carries the code and metadata in clear text. Keep the port off the internet.
Every controller with the code has the same access. The browser keeps its code
in memory until you disconnect or reload. **Stop sharing** disconnects all
controllers and revokes the code. Each start generates a new code. Sharing
continues when you return to the desktop and ends when you quit Amp. It is off
at launch.

## Amp Remote protocol v1

This protocol is independent of Apple Home Sharing. Amp serves the browser
controller at `GET /` on TCP port 8790. It requires no external assets.
Use the address on the player directly or discover players via UDP.

### Discovery

Send the ASCII bytes `AMP/1 DISCOVER` without a newline to broadcast port 8790.
Each available player replies to the sending socket with a UTF-8 JSON object
like `{"service":"amp","version":1,"name":"Living Room","port":8790}`.
Use the source IPv4 address of the datagram. Discovery is optional and
unauthenticated. Confirm the address against the screen before entering a code.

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

Send `Authorization: Bearer CODE` on every API request, using the uppercase
code without spaces. Read responses use UTF-8 JSON. Commands use POST with an
empty body. A 202 response means Amp queued the operation on the window looper.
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
`durationMs`. IDs are local to the player's library. The service never accepts
file paths or returns song files. Refresh search results when a scan finishes.

Invalid parameters return 400, missing or incorrect codes 401, missing songs
or routes 404 and unavailable command delivery 503.
