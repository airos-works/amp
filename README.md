# Amp

Amp is a native music player for Haiku styled after iTunes 8. It plays a local library
(MP3, MP4/M4A/AAC, FLAC, WAV, OGG) and writes playlists and albums to MiniDisc.

<!-- airos-ci:latest-builds:start -->
## Latest builds

Built automatically by air/OS CI from commit `462a395` on 2026-12-31 ([all files](https://github.com/airos-works/amp/releases/tag/latest)).

| Architecture | Package |
|---|---|
| arm64 | [amp-0.3.5.alpha-31-arm64.hpkg](https://github.com/airos-works/amp/releases/download/latest/amp-0.3.5.alpha-31-arm64.hpkg) |
| x86_64 | [amp-0.3.5.alpha-31-x86_64.hpkg](https://github.com/airos-works/amp/releases/download/latest/amp-0.3.5.alpha-31-x86_64.hpkg) |

Install with `pkgman install <file>`. Haiku SDK: x86_64 hrev60207-5101-gb4cf3bebb7, arm64 hrev60207-5101-gb4cf3bebb7.
<!-- airos-ci:latest-builds:end -->

## Features

- **Round Player** fills the Waveshare WS070Round with album art, large track
  details, a seek bar and touch controls. On another desktop screen, use the
  Round Player button or Command+D. Escape returns to the library.
- **Amp Remote** lets another Amp stream songs to this player. On a trusted LAN,
  tap **Remote → Start sharing** in Round Player, then choose the player beside
  the volume control in the sending Amp. Open the displayed address in a browser
  to search and play the receiver's library. Sharing starts off. Anyone on the
  same IPv4 subnet can connect without a PIN while sharing is on. HTTP is
  unencrypted. See [setup, discovery and the v1 API](docs/REMOTE.md).
- Local library scanned from configurable folders; tags read with TagLib, durations from the
  Media Kit when tags carry none, embedded and folder artwork picked up during the scan.
  Folders are listed and files are read by up to eight workers at once, each file in a few
  large reads, so a library of tens of thousands of songs on a network share is there in
  minutes.
- Browse by song list, album-grouped list with artwork, album grid, artists, and playlists;
  instant search across title, artist and album. Playlists offer the same three views
  (list, album list, cover grid) and remember their own choice; the albums and artists views
  have their own layout and hide the view buttons. The column header lives in
  its own view above the table, so it stays put and is never redrawn over the rows while
  the list scrolls. Covers and artist pictures lie on a soft drop shadow. In the artists
  view, clicking the artist's picture or name opens the artist's MusicBrainz page in the
  web browser (a MusicBrainz search when the artist cannot be told apart by name).
- Playlists: create, rename, delete, add and remove songs, drag to reorder, drag songs or
  whole albums onto a playlist in the sidebar.
- Artwork cache with online lookup through Deezer, MusicBrainz + Cover Art Archive,
  TheAudioDB and Discogs (order and keys configurable), stored under the user cache
  directory so the next launch is instant. Whatever is visible right now is fetched first.
- Transport with volume, seek bar, shuffle and repeat; play queue with "Play Next" and
  "Add to Up Next". The display shows the playing track's artwork, title, artist and album,
  elapsed and remaining time, and the source quality ("Lossless" or the bit rate); a click
  on the artwork opens the song's album with the song selected. Longer jobs (a MiniDisc
  write, a library scan) get a page of their own in the display: while more than one thing
  is going on, the arrow beside the artwork, the dots under it or a click on the text turns
  between the song and each job, like iTunes' status display.
- MiniDisc: playlists, albums and selected songs can be written to a MiniDisc in a NetMD
  recorder, in SP. The recorder appears under DEVICES with the disc's contents and a capacity
  bar; the display shows iTunes-style progress with a cancel button. Amp asks before erasing
  a disc that has songs (or adds after them) and offers to write the songs that fit when a
  playlist is too long. See `docs/MINIDISC.md`.
- Disc labels: **Print Label…** on an album, a playlist or the MiniDisc prints its label
  (artwork, title, artist, total time) on a Niimbot B1 Bluetooth label printer, sized for the
  face of a MiniDisc, with a dot-exact preview. Amp finds the printer itself and talks to it
  over a small RFCOMM implementation of its own. See `docs/LABELS.md`.
- Sonos, AirPlay 2 and Google Cast: the button right of the volume (after iTunes' AirPlay
  button, in the touch view's bar too) lists this computer and the speakers on the network:
  other Amp players, Sonos rooms, AirPlay 2 receivers (HomePods, Apple TVs, Macs) and Cast devices
  (Chromecasts, Google and Nest speakers). The list is searched in the background and shows
  at once; a speaker that answers more than one way is listed once (Sonos first). Choosing a room moves the
  playing song there from where it was, with a spinner on the button while it connects; the
  button turns blue, the volume slider sets the room's volume, and the list shows a check
  mark on the room. Choosing the room (or This Computer) again plays on here from where the
  room was. Amp serves the songs to the room itself. See `docs/SONOS.md` and
  `docs/SPEAKERS.md`.
- Quick Look: on air/OS, the space bar in Tracker plays a song in the Quick Look panel with
  Amp's own decoder and output, showing its artwork and tags with play/pause and a scrubber;
  a double click on the picture opens it in Amp. The add-on (`src/quicklook/`, shipped as
  `add-ons/quick_look/Amp`) is built when the SDK has `add-ons/quick_look/QuickLook.h`
  (`make QUICKLOOK=1` forces it).
- Library folders and the artwork sources live in one Settings window, opened from the
  **Settings** button at the bottom right of the main window or File > Settings….
- The toolbar, status bar, sidebar and list buttons draw their glyphs from Font Awesome 6
  Free (SIL OFL 1.1, icons CC BY 4.0). The font ships inside the package and is registered with
  the font server on first run, so the buttons look the same on a bare Haiku install.
- Dark mode: when the system's panels are dark (Appearance preferences), the whole window
  (toolbar, display, sidebar, lists, headers, MiniDisc pane) and the Quick Look panel switch
  to a dark palette, and back again, as soon as the colours change; no restart is needed.

## Building on Haiku R1/beta6

```sh
pkgman install curl_devel openssl3_devel sqlite_devel taglib2_devel
make -j6            # build-haiku/Amp
make package        # artifacts/amp-<version>-x86_64.hpkg
```

The development VM workflow (sync sources, build, screenshots) is described in
`docs/VM.md`; the code layout in `docs/ARCHITECTURE.md`; MiniDisc writing, its tools and
tests in `docs/MINIDISC.md`. `make check` runs the core unit tests, `make mdtool` builds a
command-line NetMD tool and `make scantool` one that times the library scanner on real
folders (`build-haiku/scantool [-j workers] folder...`, with a scratch library). `make labeltool`
renders, finds and prints disc labels without the application (`docs/LABELS.md`), and
`make sonostool` lists Sonos rooms and plays a file on one (`docs/SONOS.md`), `make
speakertool` lists every speaker and plays on an AirPlay or Cast one (`docs/SPEAKERS.md`). `make icon`
rebuilds the vector application icon and prepares the MiniDisc pictures in
`resources/images` from `resources/branding/source` (Python 3 with Pillow). `tools/ws.sh` and `tools/ws-build.sh` do for the owner's
workstation (a bare-metal Haiku machine with the test recorder) what `tools/haiku.sh` and
`tools/sync-build.sh` do for the VM.

## Music Assistant

Earlier versions also streamed from a [Music Assistant](https://www.music-assistant.io)
server. That support was removed in `0.3.5~alpha-10` (issue #12); it can be restored from the
git history. On the first start of a newer version the library drops the songs, playlists and
artwork that came from the server, and local playlists keep their local songs.

## License

MIT. Bundles the nlohmann JSON library (MIT, see `vendor/nlohmann`) and the Font Awesome 6
Free font (fonts SIL OFL 1.1, icons CC BY 4.0, see `vendor/fontawesome`).

## Native application icon

The icon was redesigned on 26 October 2026 as an original rounded loudspeaker with a flowing blue music note.
Its metal flange, rubber surround, recessed cone and domed center cap make the speaker recognizable.
It follows the [Haiku icon guidelines](https://www.haiku-os.org/development/icon-guidelines):
upright edges and restrained perspective,
light from the upper left, darker right faces, a rightward floor shadow and
a black silhouette outline one pixel wide at 32px. Broad details target 16px
and 32px. The artwork is MIT-licensed and drawn directly in vectors, without
fonts, traced bitmaps or vendor artwork.

```sh
python3 tools/make-icon.py
```

This regenerates `resources/branding/amp-icon.hvif` and its matching `.svg`.
The `.rdef` imports the HVIF for the app, Tracker and Deskbar. Optional positional
arguments select an output HVIF and a host preview PNG (the latter needs Pillow).
For authoritative previews on Haiku, use the same native renderer as Tracker:

```sh
g++ -std=c++17 tools/render-icon.cpp -o /tmp/render-amp-icon -lbe -ltranslation
/tmp/render-amp-icon resources/branding/amp-icon.hvif resources/branding/amp-icon-preview.png 256
```

The checked-in PNG preview is a native render. Check changes at 16, 32, 64 and
128px on light and dark backgrounds before replacing the icon.
[Artwork attribution](resources/ICON-ATTRIBUTION.md) records the files and licence.
Package version `0.3.5~alpha-7` includes this refinement.
