// Unit tests for Amp's portable core. Build and run with `make check` (on Haiku) or compile
// this file with src/core on any system with a C++17 compiler.
#include "core/ArtistLinks.h"
#include "core/Http.h"
#include "core/Json.h"
#include "core/Sharing.h"
#include "core/MediaServer.h"
#include "core/Sonos.h"
#include "core/AirPlay.h"
#include "core/Cast.h"
#include "core/Crypto.h"
#include "core/Mdns.h"
#include "core/Plist.h"
#include "core/Speakers.h"
#include "core/Des.h"
#include "core/ImageCache.h"
#include "core/Library.h"
#include "core/NetMD.h"
#include "core/NetMDSimulator.h"
#include "core/Niimbot.h"
#include "core/Resampler.h"
#include "core/Scanner.h"
#include "core/Settings.h"
#include "core/TagStream.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <sqlite3.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace amp;

namespace {

int gFailures = 0;

void Check(bool condition, const char* what, int line)
{
    if (!condition) {
        fprintf(stderr, "FAILED (line %d): %s\n", line, what);
        gFailures++;
    }
}

#define CHECK(condition) Check((condition), #condition, __LINE__)

netmd::Bytes Hex(const char* text)
{
    return netmd::Query(text).Data();
}

std::string ToHex(const netmd::Bytes& bytes)
{
    std::string text;
    char digits[3];
    for (uint8_t b : bytes) {
        snprintf(digits, sizeof(digits), "%02x", b);
        text += digits;
    }
    return text;
}

// Serves generated PCM without a file.
class ToneSource : public netmd::PcmSource {
public:
    explicit ToneSource(uint64_t bytes) : fLeft(bytes) {}
    size_t Read(uint8_t* buffer, size_t length) override
    {
        size_t count = (size_t)std::min<uint64_t>(length, fLeft);
        for (size_t i = 0; i < count; i++)
            buffer[i] = (uint8_t)(fPosition++ * 7);
        fLeft -= count;
        return count;
    }

private:
    uint64_t fLeft;
    uint64_t fPosition = 0;
};

void TestDes()
{
    netmd::Bytes key = Hex("133457799BBCDFF1");
    netmd::Bytes plain = Hex("0123456789ABCDEF");
    uint8_t out[8];
    Des(key.data()).EncryptEcb(plain.data(), out, 8);
    CHECK(ToHex(netmd::Bytes(out, out + 8)) == "85e813540f0ab405");
    uint8_t back[8];
    Des(key.data()).DecryptEcb(out, back, 8);
    CHECK(memcmp(back, plain.data(), 8) == 0);

    netmd::Bytes mac = netmd::RetailMac(Hex("123456789abcdef00fedcba987654321"), Hex("0011223344556677 8899aabbccddeeff"));
    CHECK(ToHex(mac) == "d1747712a78fe4b0");
}

void TestTitles()
{
    CHECK(netmd::SanitizeTitle("Bj\xc3\xb6rk \xe2\x80\x93 J\xc3\xb3ga") == "Bjork - Joga");
    CHECK(netmd::SanitizeTitle("  a  \\ b ~ ") == "a / b -");
    CHECK(netmd::SanitizeTitle("\xe6\x9d\xb1\xe4\xba\xac") == "");
    CHECK(netmd::TitleCells("") == 0);
    CHECK(netmd::TitleCells("1234567") == 1);
    CHECK(netmd::TitleCells("12345678") == 2);
    std::vector<std::string> titles(30, std::string(40, 'x'));
    std::vector<std::string> fitted = netmd::FitTitles(titles, 100);
    int cells = 0;
    for (const std::string& title : fitted)
        cells += netmd::TitleCells(title);
    CHECK(cells <= 100);
    CHECK(fitted[0].size() >= 14); // shortened evenly, not dropped
    fitted = netmd::FitTitles(titles, 10);
    int kept = 0;
    for (const std::string& title : fitted)
        kept += !title.empty();
    CHECK(kept == 10);
    CHECK(netmd::FormatFrames(512 * 65) == "1:05");
    // measured: songs of 34, 41, 28, 37 and 45 s took 3:22 of an erased disc
    int64_t used = 0;
    for (int seconds : {34, 41, 28, 37, 45})
        used += netmd::SPFramesForDuration(seconds * 1000 + 40);
    CHECK(used / 512 == 202);
    CHECK(netmd::FormatFrames((int64_t)512 * 3725) == "1:02:05");
}

void TestResampler()
{
    Resampler resampler(48000, 44100, 2);
    std::vector<float> input(48000 * 2), output;
    for (size_t i = 0; i < 48000; i++)
        input[i * 2] = input[i * 2 + 1] = 0.5f * (float)sin(2 * M_PI * 1000 * i / 48000.0);
    for (size_t i = 0; i < 48000; i += 1000)
        resampler.Process(&input[i * 2], 1000, output);
    resampler.Flush(output);
    CHECK(output.size() == 44100 * 2);
    float peak = 0;
    for (size_t i = 4410 * 2; i < output.size() - 4410 * 2; i++)
        peak = std::max(peak, std::fabs(output[i]));
    CHECK(std::fabs(peak - 0.5f) < 0.001f);
}

void TestProtocol()
{
    netmd::Simulator simulator;
    simulator.discTitle = "Old Disc";
    simulator.tracks.push_back({"Old Song", 512 * 200, netmd::kEncodingLP2});
    netmd::Device device(simulator);
    device.Flush();
    netmd::DiscInfo info = device.ReadDiscInfo();
    CHECK(info.present);
    CHECK(info.writable);
    CHECK(info.title == "Old Disc");
    CHECK(info.trackCount == 1);
    CHECK(info.totalFrames == (int64_t)80 * 60 * 512);
    CHECK(info.leftFrames == info.totalFrames - 512 * 100); // LP2 takes half the SP space
    device.ReadContents(info);
    CHECK(info.tracks.size() == 1 && info.tracks[0].title == "Old Song");
    CHECK(info.tracks[0].encoding == netmd::kEncodingLP2);

    device.EraseDisc();
    device.SetDiscTitle("New Disc");
    uint64_t bytes = (uint64_t)netmd::kPcmBytesPerSecond * 3 + 1000; // not a whole frame
    ToneSource source(bytes);
    uint64_t lastSent = 0;
    int track = netmd::DownloadTrack(device, source, bytes, "First Song",
        [&](const netmd::DownloadProgress& progress) { lastSent = progress.sent; });
    CHECK(track == 0);
    CHECK(lastSent % netmd::kPcmFrameSize == 0 && lastSent >= bytes);
    info = device.ReadDiscInfo();
    device.ReadContents(info);
    CHECK(info.title == "New Disc");
    CHECK(info.trackCount == 1);
    CHECK(info.tracks.size() == 1 && info.tracks[0].title == "First Song");
    CHECK(info.tracks[0].frames >= 512 * 3);

    // groups: the disc title is the part before the first "//"
    device.SetDiscTitle("0;Mix Tape//1;Side A//");
    info = device.ReadDiscInfo();
    CHECK(info.title == "Mix Tape");
    CHECK(info.rawTitle == "0;Mix Tape//1;Side A//");

    // a write-protected disc refuses the upload
    simulator.writeProtected = true;
    info = device.ReadDiscInfo();
    CHECK(info.writeProtected);
    bool rejected = false;
    try {
        ToneSource more(bytes);
        netmd::DownloadTrack(device, more, bytes, "Nope");
    } catch (const netmd::Error& error) {
        rejected = error.kind() == netmd::Error::kRejected;
        netmd::Recover(device);
    }
    CHECK(rejected);
}

// ---- library, queue and scanner -------------------------------------------

std::string TempFolder(const char* name)
{
    const char* base = getenv("TMPDIR");
    std::string path = std::string(base && *base ? base : "/tmp") + "/amp-test-" + name + "-" + std::to_string((long)getpid());
    std::string command = "rm -rf '" + path + "'";
    if (system(command.c_str()) != 0)
        fprintf(stderr, "cannot clear %s\n", path.c_str());
    mkdir(path.c_str(), 0755);
    return path;
}

void RemoveFolder(const std::string& path)
{
    std::string command = "rm -rf '" + path + "'";
    if (system(command.c_str()) != 0)
        fprintf(stderr, "cannot remove %s\n", path.c_str());
}

void WriteBytes(const std::string& path, const std::string& bytes)
{
    std::ofstream out(path, std::ios::binary);
    out.write(bytes.data(), (std::streamsize)bytes.size());
}

// One second of silence, 8 kHz mono 16 bit: the smallest file TagLib reads a length from.
std::string WavFile(int seconds = 1)
{
    uint32_t dataSize = 8000 * 2 * seconds;
    std::string wav = "RIFF";
    auto u32 = [&](uint32_t v) { for (int i = 0; i < 4; i++) wav += (char)(v >> (8 * i)); };
    auto u16 = [&](uint16_t v) { for (int i = 0; i < 2; i++) wav += (char)(v >> (8 * i)); };
    u32(36 + dataSize);
    wav += "WAVEfmt ";
    u32(16);
    u16(1);
    u16(1);
    u32(8000);
    u32(16000);
    u16(2);
    u16(16);
    wav += "data";
    u32(dataSize);
    wav.append(dataSize, 0);
    return wav;
}

Track MakeTrack(const std::string& uri, const std::string& album)
{
    Track track;
    track.uri = uri;
    track.title = uri;
    track.artist = "Artist";
    track.album = album;
    track.durationMs = 1000;
    return track;
}

// Versions up to 0.3.5~alpha-9 kept what Music Assistant served in the library: a database
// from one of them comes back with only the local songs and playlists (#12).
void TestMusicAssistantDataRemoved()
{
    std::string folder = TempFolder("library");
    std::string path = folder + "/library.db";
    {
        sqlite3* db = nullptr;
        CHECK(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
        const char* old = R"SQL(
CREATE TABLE tracks (
    id INTEGER PRIMARY KEY, source INTEGER NOT NULL DEFAULT 0, uri TEXT NOT NULL UNIQUE,
    title TEXT, artist TEXT, album_artist TEXT, album TEXT, genre TEXT, year INTEGER,
    track INTEGER, disc INTEGER, duration_ms INTEGER, size INTEGER, mtime INTEGER, bitrate INTEGER,
    ma_item_id TEXT, ma_album_uri TEXT, ma_artist_uri TEXT, art TEXT, date_added INTEGER,
    in_library INTEGER DEFAULT 1, lossless INTEGER DEFAULT 0);
CREATE INDEX tracks_source ON tracks(source);
CREATE TABLE playlists (
    id INTEGER PRIMARY KEY, source INTEGER NOT NULL DEFAULT 0, name TEXT NOT NULL,
    ma_uri TEXT, ma_item_id TEXT, sync_ma INTEGER DEFAULT 0, editable INTEGER DEFAULT 1, modified INTEGER,
    dynamic INTEGER DEFAULT 0);
CREATE TABLE playlist_tracks (
    playlist_id INTEGER NOT NULL, position INTEGER NOT NULL, track_id INTEGER NOT NULL,
    PRIMARY KEY (playlist_id, position));
CREATE TABLE ma_albums (uri TEXT PRIMARY KEY, item_id TEXT, name TEXT, artist TEXT, year INTEGER, art TEXT);
CREATE TABLE ma_artists (uri TEXT PRIMARY KEY, item_id TEXT, name TEXT, art TEXT);
CREATE TABLE album_art (key TEXT PRIMARY KEY, art TEXT);
INSERT INTO tracks (id, source, uri, title, artist, album) VALUES
    (1, 0, '/music/a.flac', 'A', 'Artist', 'Local Album'),
    (2, 0, '/music/b.flac', 'B', 'Artist', 'Local Album'),
    (3, 1, 'library://track/5', 'Streamed', 'Artist', 'Streamed Album'),
    (4, 1, 'tidal--x://track/9', 'Provider', 'Artist', 'Provider Album');
UPDATE tracks SET in_library = 0 WHERE id = 4;
INSERT INTO playlists (id, source, name, ma_uri, ma_item_id, sync_ma) VALUES
    (1, 0, 'Mixed', 'library://playlist/88', '88', 1),
    (2, 1, 'Server Playlist', 'library://playlist/77', '77', 0),
    (3, 0, 'Plain', '', '', 0);
INSERT INTO playlist_tracks VALUES (1, 0, 1), (1, 1, 3), (1, 2, 2), (2, 0, 3), (2, 1, 4), (3, 0, 2);
INSERT INTO ma_albums VALUES ('library://album/1', '1', 'Streamed Album', 'Artist', 0, 'ma:1');
INSERT INTO ma_artists VALUES ('library://artist/1', '1', 'Artist', 'ma:2');
)SQL";
        CHECK(sqlite3_exec(db, old, nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(db);
    }
    for (int pass = 0; pass < 2; pass++) {
        // and once more: what was removed stays removed, and the old columns do no harm
        Library library(path);
        std::string error;
        CHECK(library.Open(error));
        CHECK(library.TrackCount() == (pass == 0 ? 2u : 3u));
        CHECK(library.AllAlbumIds().size() == 1);
        std::vector<int64_t> playlists = library.AllPlaylistIds();
        CHECK(playlists.size() == (pass == 0 ? 2u : 3u));
        {
            Library::Locker locker(library);
            CHECK(library.TrackByUri("library://track/5") == nullptr);
            CHECK(library.TrackByUri("tidal--x://track/9") == nullptr);
            CHECK(library.PlaylistById(2) == nullptr);
            const Playlist* mixed = library.PlaylistById(1);
            CHECK(mixed && mixed->name == "Mixed");
            if (pass == 0)
                CHECK(mixed && mixed->trackIds == std::vector<int64_t>({1, 2}));
            const Playlist* plain = library.PlaylistById(3);
            CHECK(plain && plain->trackIds == std::vector<int64_t>({2}));
        }
        if (pass == 0) {
            std::vector<Track> added = {MakeTrack("/music/c.flac", "Local Album")};
            std::vector<int64_t> ids = library.UpsertTracks(added, true);
            int64_t fresh = library.CreatePlaylist("Fresh");
            CHECK(fresh != 0 && library.AddToPlaylist(fresh, ids));
            library.AddToPlaylist(1, ids);
        } else {
            Library::Locker locker(library);
            const Playlist* mixed = library.PlaylistById(1);
            CHECK(mixed && mixed->trackIds.size() == 3 && mixed->trackIds[1] == 2);
            CHECK(library.TrackByUri("/music/c.flac") != nullptr);
        }
    }
    {
        sqlite3* db = nullptr;
        CHECK(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
        sqlite3_stmt* stmt = nullptr;
        CHECK(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM sqlite_master WHERE name IN ('ma_albums', 'ma_artists', 'tracks_source')",
            -1, &stmt, nullptr) == SQLITE_OK);
        CHECK(sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0) == 0);
        sqlite3_finalize(stmt);
        sqlite3_close(db);
    }
    RemoveFolder(folder);
}

// Pictures fetched from a Music Assistant server ("ma:", "mau:", "map:" keys) leave the
// artwork cache when it opens; everything else stays.
void TestImageCacheDropsServerArt()
{
    std::string folder = TempFolder("art");
    Settings settings(folder + "/settings.json");
    std::string jpeg = std::string("\xff\xd8\xff\xe0") + std::string(124, 'x');
    {
        ImageCache images(folder + "/art", settings);
        CHECK(images.Open());
        CHECK(images.Store("ma:12", jpeg, "image/jpeg"));
        CHECK(images.Store("map:34", jpeg, "image/jpeg"));
        CHECK(images.Store(MakeAlbumArtKey("Artist", "Album"), jpeg, "image/jpeg"));
    }
    {
        ImageCache images(folder + "/art", settings);
        CHECK(images.Open());
        CHECK(!images.Has("ma:12") && !images.Has("map:34"));
        CHECK(images.Has(MakeAlbumArtKey("Artist", "Album")));
    }
    RemoveFolder(folder);
}

// Album and artist ids are handed out afresh by every index rebuild; a view that opened an
// album finds it again by artist and name (#9).
void TestAlbumIdsAcrossRebuild()
{
    std::string folder = TempFolder("library-ids");
    {
        Library library(folder + "/library.db");
        std::string error;
        CHECK(library.Open(error));
        std::vector<Track> first = {MakeTrack("/music/m/1.flac", "Middle Album")};
        library.UpsertTracks(first, true);
        int64_t middle = library.AlbumIdFor("Artist", "Middle Album");
        CHECK(middle != 0);
        CHECK(library.AlbumById(middle) != nullptr && library.AlbumById(middle)->name == "Middle Album");
        CHECK(library.AlbumIdFor("Artist", "No Such Album") == 0);
        // songs read before it in the next scan push the album to another id
        std::vector<Track> earlier = {MakeTrack("/music/a/1.flac", "Album A"),
            MakeTrack("/music/a/2.flac", "Album B")};
        library.UpsertTracks(earlier, true);
        int64_t again = library.AlbumIdFor("artist", "middle album"); // the key ignores case
        CHECK(again != 0);
        CHECK(library.AlbumById(again)->name == "Middle Album");
        CHECK(library.AlbumById(again)->trackIds.size() == 1);
        bool moved = again != middle || library.AlbumById(middle)->name != "Middle Album";
        CHECK(moved || library.AllAlbumIds().size() == 3);
        CHECK(library.ArtistIdFor("Artist") != 0);
    }
    unlink((folder + "/library.db").c_str());
    rmdir(folder.c_str());
}

void TestTagStream()
{
    std::string folder = TempFolder("stream");
    std::string bytes;
    for (int i = 0; i < 700 * 1024 + 123; i++)
        bytes += (char)((i * 131 + (i >> 9)) & 0xff);
    WriteBytes(folder + "/data.bin", bytes);
    TagStream stream(folder + "/data.bin");
    CHECK(stream.isOpen());
    CHECK(stream.length() == (TagLib::offset_t)bytes.size());
    struct Read { long position; size_t length; };
    const Read reads[] = {{0, 10}, {10, 4000}, {(long)bytes.size() - 128, 128}, {(long)bytes.size() - 160, 32},
        {300000, 8}, {300008, 100000}, {299990, 40}, {60000, 10000}, {(long)bytes.size() - 5, 50}, {123456, 300000},
        {0, bytes.size()}};
    for (const Read& read : reads) {
        stream.seek(read.position);
        TagLib::ByteVector block = stream.readBlock(read.length);
        size_t expected = std::min(read.length, bytes.size() - (size_t)read.position);
        CHECK(block.size() == expected);
        CHECK(memcmp(block.data(), bytes.data() + read.position, block.size()) == 0);
        CHECK(stream.tell() == (TagLib::offset_t)(read.position + expected));
    }
    stream.seek(-16, TagLib::IOStream::End);
    CHECK(stream.readBlock(64).size() == 16);
    CHECK(stream.readBlock(64).isEmpty());
    // everything was read once at most
    CHECK(stream.BytesRead() == (off_t)bytes.size());
    TagStream missing(folder + "/nothing.bin");
    CHECK(!missing.isOpen());
    CHECK(missing.readBlock(10).isEmpty());
    RemoveFolder(folder);
}

// ---- MP4 ------------------------------------------------------------------

std::string Be32(uint32_t value)
{
    std::string bytes;
    for (int shift = 24; shift >= 0; shift -= 8)
        bytes += (char)(value >> shift);
    return bytes;
}

std::string Mp4Box(const char* type, const std::string& body)
{
    return Be32((uint32_t)(8 + body.size())) + type + body;
}

// An audio file in MP4: `fragments` > 0 puts the sound into that many moof/mdat pairs and
// the length into mehd, as streaming services write their downloads.
std::string Mp4File(const char* codec, uint32_t timescale, uint32_t duration, int fragments)
{
    std::string mvhd = Be32(0) + Be32(0) + Be32(0) + Be32(timescale) + Be32(fragments ? 0 : duration) + std::string(80, 0);
    std::string mdhd = Be32(0) + Be32(0) + Be32(0) + Be32(timescale) + Be32(fragments ? 0 : duration) + Be32(0);
    std::string hdlr = Be32(0) + Be32(0) + "soun" + std::string(12, 0) + std::string(1, 0);
    std::string entry = Be32(36) + codec + std::string(6, 0) + std::string("\0\1", 2) + std::string(8, 0)
        + std::string("\0\2\0\x10", 4) + std::string(4, 0) + Be32(timescale << 16);
    std::string stsd = Be32(0) + Be32(1) + entry;
    std::string stbl = Mp4Box("stsd", stsd) + Mp4Box("stts", Be32(0) + Be32(0)) + Mp4Box("stsc", Be32(0) + Be32(0))
        + Mp4Box("stsz", Be32(0) + Be32(0) + Be32(0)) + Mp4Box("stco", Be32(0) + Be32(0));
    std::string trak = Mp4Box("tkhd", std::string(84, 0))
        + Mp4Box("mdia", Mp4Box("mdhd", mdhd) + Mp4Box("hdlr", hdlr) + Mp4Box("minf", Mp4Box("smhd", std::string(8, 0)) + Mp4Box("stbl", stbl)));
    std::string moov = Mp4Box("mvhd", mvhd) + Mp4Box("trak", trak);
    if (fragments)
        moov += Mp4Box("mvex", Mp4Box("mehd", Be32(0) + Be32(duration)) + Mp4Box("trex", std::string(24, 0)));
    std::string file = Mp4Box("ftyp", std::string("M4A ") + Be32(0) + "M4A mp42isom") + Mp4Box("moov", moov);
    if (!fragments)
        file += Mp4Box("mdat", std::string(20000, 'a'));
    for (int i = 0; i < fragments; i++)
        file += Mp4Box("moof", Mp4Box("mfhd", Be32(0) + Be32(i + 1))) + Mp4Box("mdat", std::string(20000, 'a'));
    return file;
}

void TestMp4()
{
    std::string folder = TempFolder("mp4");
    {
        WriteBytes(folder + "/fragmented.m4a", Mp4File("fLaC", 96000, 96000 * 312, 60));
        TagStream stream(folder + "/fragmented.m4a");
        Mp4Info info;
        CHECK(ReadMp4Info(stream, info));
        CHECK(info.fragmented);
        CHECK(info.durationMs == 312000);
        CHECK(info.codec == "fLaC");
        CHECK(stream.ReadCount() <= 4); // not one read for each fragment
        Track track;
        CHECK(Scanner::ReadTrack(folder + "/fragmented.m4a", track, nullptr, nullptr));
        CHECK(track.durationMs == 312000);
        CHECK(track.lossless);
        CHECK(track.bitrate == (int)(track.sizeBytes * 8 / 312000));
    }
    {
        WriteBytes(folder + "/plain.m4a", Mp4File("mp4a", 44100, 44100 * 200, 0));
        TagStream stream(folder + "/plain.m4a");
        Mp4Info info;
        CHECK(ReadMp4Info(stream, info));
        CHECK(!info.fragmented);
        CHECK(info.durationMs == 200000);
        CHECK(info.codec == "mp4a");
        Track track;
        CHECK(Scanner::ReadTrack(folder + "/plain.m4a", track, nullptr, nullptr));
        CHECK(track.durationMs == 200000);
        CHECK(!track.lossless);
    }
    {
        // not an MP4 file at all, and one that ends inside a box
        WriteBytes(folder + "/noise.m4a", std::string(5000, 'x'));
        TagStream noise(folder + "/noise.m4a");
        Mp4Info info;
        CHECK(!ReadMp4Info(noise, info));
        std::string cut = Mp4File("alac", 44100, 44100, 3);
        WriteBytes(folder + "/cut.m4a", cut.substr(0, 300));
        TagStream stream(folder + "/cut.m4a");
        CHECK(!ReadMp4Info(stream, info));
        Track track;
        Scanner::ReadTrack(folder + "/cut.m4a", track, nullptr, nullptr); // must not crash
    }
    RemoveFolder(folder);
}

void TestScanner()
{
    std::string folder = TempFolder("scan");
    std::string music = folder + "/music";
    mkdir(music.c_str(), 0755);
    const int kArtists = 6, kAlbums = 3, kSongs = 5;
    // a PNG header is all the cache looks at
    std::string picture = std::string("\x89PNG\r\n\x1a\n", 8) + std::string(64, 'x');
    for (int a = 0; a < kArtists; a++) {
        std::string artist = music + "/Artist " + std::to_string(a);
        mkdir(artist.c_str(), 0755);
        for (int b = 0; b < kAlbums; b++) {
            std::string album = artist + "/Album " + std::to_string(b);
            mkdir(album.c_str(), 0755);
            for (int c = 0; c < kSongs; c++)
                WriteBytes(album + "/0" + std::to_string(c + 1) + " Song " + std::to_string(c) + ".wav", WavFile());
            if (b != 2)
                WriteBytes(album + (b == 0 ? "/cover.png" : "/Folder.PNG"), picture);
            WriteBytes(album + "/notes.txt", "not music");
        }
    }
    const int kTotal = kArtists * kAlbums * kSongs;
    {
        Settings settings(folder + "/settings.json");
        Library library(folder + "/library.db");
        std::string error;
        CHECK(library.Open(error));
        ImageCache images(folder + "/art", settings);
        CHECK(images.Open());
        Scanner scanner(library, images);
        scanner.SetWorkerCount(6);
        std::mutex mutex;
        std::string last;
        bool done = false;
        scanner.onProgress = [&](const std::string& text, bool finished) {
            std::lock_guard<std::mutex> lock(mutex);
            last = text;
            done = finished;
        };
        auto scan = [&](bool force) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                done = false;
            }
            scanner.Start({music + "/"}, force);
            while (scanner.IsRunning())
                usleep(10000);
            scanner.Stop();
            std::lock_guard<std::mutex> lock(mutex);
            CHECK(done);
            return last;
        };
        std::string result = scan(false);
        CHECK(result == "Scan finished: " + std::to_string(kTotal) + " new or changed, 0 removed");
        CHECK(library.TrackCount() == (size_t)kTotal);
        CHECK(library.AllAlbumIds().size() == (size_t)(kArtists * kAlbums));
        CHECK(library.AllArtistIds().size() == (size_t)kArtists);
        {
            Library::Locker locker(library);
            const Track* track = library.TrackByUri(music + "/Artist 2/Album 1/03 Song 2.wav");
            CHECK(track != nullptr);
            if (track) {
                // untagged files take their names from the folders and the file
                CHECK(track->artist == "Artist 2");
                CHECK(track->album == "Album 1");
                CHECK(track->title == "Song 2");
                CHECK(track->trackNumber == 3);
                CHECK(track->durationMs == 1000);
                CHECK(track->lossless);
                CHECK(images.Has(track->art));
            }
            const Track* bare = library.TrackByUri(music + "/Artist 2/Album 2/01 Song 0.wav");
            CHECK(bare && !images.Has(bare->art)); // the album without a picture
        }
        CHECK(scan(false) == "Library up to date");
        CHECK(scan(true) == "Scan finished: " + std::to_string(kTotal) + " new or changed, 0 removed");
        CHECK(library.TrackCount() == (size_t)kTotal);

        // one song changes, one goes, one album is added
        WriteBytes(music + "/Artist 0/Album 0/01 Song 0.wav", WavFile(2));
        unlink((music + "/Artist 0/Album 0/02 Song 1.wav").c_str());
        std::string added = music + "/Artist 0/Album 9";
        mkdir(added.c_str(), 0755);
        WriteBytes(added + "/01 New.wav", WavFile());
        CHECK(scan(false) == "Scan finished: 2 new or changed, 1 removed");
        CHECK(library.TrackCount() == (size_t)kTotal);
        {
            Library::Locker locker(library);
            const Track* changed = library.TrackByUri(music + "/Artist 0/Album 0/01 Song 0.wav");
            CHECK(changed && changed->durationMs == 2000);
            CHECK(library.TrackByUri(music + "/Artist 0/Album 0/02 Song 1.wav") == nullptr);
            CHECK(library.TrackByUri(added + "/01 New.wav") != nullptr);
        }

        // a library folder that cannot be read (a share that is not mounted) keeps its songs
        std::string away = folder + "/music-away";
        CHECK(rename(music.c_str(), away.c_str()) == 0);
        CHECK(scan(false) == "Library up to date");
        CHECK(library.TrackCount() == (size_t)kTotal);
        mkdir(music.c_str(), 0755);
        CHECK(scan(false) == "Library up to date"); // mounted, but empty
        CHECK(library.TrackCount() == (size_t)kTotal);
        rmdir(music.c_str());
        CHECK(rename(away.c_str(), music.c_str()) == 0);
        // a folder that was deleted takes its songs along
        RemoveFolder(music + "/Artist 5");
        CHECK(scan(false) == "Scan finished: 0 new or changed, " + std::to_string(kAlbums * kSongs) + " removed");
        CHECK(library.TrackCount() == (size_t)(kTotal - kAlbums * kSongs));
    }
    RemoveFolder(folder);
}

} // namespace

void TestArtistLinks()
{
    const std::string tool = "b0b1a3ea-3fe1-4e3f-8a4b-0a8d9f5ee7a4";
    const std::string other = "5b11f4ce-a62d-471e-81fc-a69a8278c7da";
    CHECK(ArtistLinks::IsMbid(tool));
    CHECK(!ArtistLinks::IsMbid("b0b1a3ea-3fe1-4e3f-8a4b-0a8d9f5ee7a"));
    CHECK(!ArtistLinks::IsMbid("b0b1a3ea_3fe1-4e3f-8a4b-0a8d9f5ee7a4"));
    CHECK(!ArtistLinks::IsMbid("g0b1a3ea-3fe1-4e3f-8a4b-0a8d9f5ee7a4"));
    CHECK(ArtistLinks::ArtistUrl(tool) == "https://musicbrainz.org/artist/" + tool);
    CHECK(ArtistLinks::SearchUrl("Sigur Rós & Co") ==
        "https://musicbrainz.org/search?query=Sigur%20R%C3%B3s%20%26%20Co&type=artist&method=indexed");
    CHECK(ArtistLinks::PageUrl("Tool", tool) == ArtistLinks::ArtistUrl(tool));
    CHECK(ArtistLinks::PageUrl("Tool", "") == ArtistLinks::SearchUrl("Tool"));
    // an artist search: exactly one artist of the name is taken, a shared name is not
    std::string one = "{\"artists\":[{\"id\":\"" + tool + "\",\"name\":\"TOOL\",\"score\":100},"
        "{\"id\":\"" + other + "\",\"name\":\"Toolshed\",\"score\":80}]}";
    CHECK(ArtistLinks::PickArtist("Tool", one) == tool);
    std::string two = "{\"artists\":[{\"id\":\"" + tool + "\",\"name\":\"Nirvana\"},"
        "{\"id\":\"" + other + "\",\"name\":\"Nirvana\"}]}";
    CHECK(ArtistLinks::PickArtist("Nirvana", two).empty());
    CHECK(ArtistLinks::PickArtist("Tool", "not json").empty());
    CHECK(ArtistLinks::PickArtist("Tool", "{\"artists\":null}").empty());
    // a release search names the credited artist
    std::string releases = "{\"releases\":[{\"id\":\"x\",\"artist-credit\":[{\"name\":\"AC/DC\","
        "\"artist\":{\"id\":\"" + other + "\",\"name\":\"AC/DC\"}}]}]}";
    CHECK(ArtistLinks::PickCreditedArtist("ACDC", releases) == other);
    CHECK(ArtistLinks::PickCreditedArtist("Tool", releases).empty());
    // what is learned is kept in the cache directory
    char folder[] = "/tmp/amp-links-XXXXXX";
    CHECK(mkdtemp(folder) != nullptr);
    ArtistLinks& links = ArtistLinks::Shared();
    links.Open(folder);
    links.Remember("Tool", tool);
    links.Remember("Nobody", "not an id");
    CHECK(links.Known("tool") == tool);
    CHECK(links.Known("Nobody").empty());
    std::ifstream saved(std::string(folder) + "/artist-mbids.json");
    std::string text((std::istreambuf_iterator<char>(saved)), std::istreambuf_iterator<char>());
    CHECK(text.find(tool) != std::string::npos);
    unlink((std::string(folder) + "/artist-mbids.json").c_str());
    rmdir(folder);
}

void TestNiimbot()
{
    using namespace niimbot;
    auto hex = [](const Bytes& bytes) {
        std::string out;
        char cell[4];
        for (uint8_t b : bytes) {
            snprintf(cell, sizeof(cell), "%02x", b);
            out += cell;
        }
        return out;
    };
    // packets as a B1 (firmware 15.55) took them
    CHECK(hex(Encode(kConnect, Bytes{1})) == "035555c10101c1aaaa");
    CHECK(hex(Encode(kPrinterInfo, Bytes{kInfoModelId})) == "5555400108" "49aaaa");
    CHECK(hex(Encode(PrintStart(1))) == "55550107000100000000000" "7aaaa");
    CHECK(hex(Encode(PageSize(240, 384, 1))) == "5555130600f001800001" "65aaaa");

    // answers cut out of a stream with noise, a broken packet and a split
    Parser parser;
    Bytes stream = {0x00, 0x55, 0x55, 0xc2, 0x01, 0x03, 0xc0, 0xaa, 0xaa,
        0x55, 0x55, 0x48, 0x02, 0x10, 0x00, 0x00, 0xaa, 0xaa, // bad check byte
        0x55, 0x55, 0x48, 0x02, 0x10, 0x00, 0x5a, 0xaa};
    parser.Feed(stream.data(), stream.size());
    Packet packet;
    CHECK(parser.Next(packet) && packet.command == kAnswerConnect && packet.data == Bytes{3});
    CHECK(!parser.Next(packet));
    uint8_t tail = 0xaa;
    parser.Feed(&tail, 1);
    CHECK(parser.Next(packet) && packet.command == 0x48 && packet.data == (Bytes{0x10, 0x00}));
    CHECK(ModelById(packet.data[0] << 8 | packet.data[1]) != nullptr);
    CHECK(ModelById(1) == nullptr);

    // the roll's tag, as the printer sent it
    Packet rfid{kAnswerRfidInfo, Bytes{0x88, 0x1d, 0xc7, 0xe7, 0xf2, 0x1e, 0x10, 0x80, 0x08, '1', '0', '2', '6',
        '2', '2', '6', '0', 0x10, 'P', 'Z', '1', 'I', '8', '1', '7', '4', '0', '5', '0', '0', '3', '7', '3', '4',
        0x01, 0x14, 0x00, 0x02, 0x01, 0x00, 0xe6}};
    RfidInfo info;
    CHECK(ParseRfidInfo(rfid, info) && info.present && info.barcode == "10262260" && info.total == 276
        && info.used == 2 && info.type == 1);
    CHECK(ParseRfidInfo(Packet{kAnswerRfidInfo, Bytes{0}}, info) && !info.present);

    // rows: blank runs, repeats, sparse rows as positions, full rows as bits
    Raster raster(384, 10);
    for (int y = 2; y < 5; y++)
        for (int x = 0; x < 384; x += 2)
            raster.Set(x, y);
    raster.Set(5, 7);
    raster.Set(200, 7);
    std::vector<Packet> rows = RowPackets(raster, 384);
    CHECK(rows.size() == 5);
    CHECK(rows[0].command == kEmptyRows && rows[0].data == (Bytes{0, 0, 2}));
    CHECK(rows[1].command == kBitmapRow && rows[1].data.size() == 6 + 48);
    CHECK(rows[1].data[2] == 64 && rows[1].data[3] == 64 && rows[1].data[4] == 64 && rows[1].data[5] == 3);
    CHECK(rows[2].command == kEmptyRows && rows[2].data == (Bytes{0, 5, 2}));
    CHECK(rows[3].command == kBitmapRowIndexed && rows[3].data == (Bytes{0, 7, 1, 1, 0, 1, 0, 5, 0, 200}));
    CHECK(rows[4].command == kEmptyRows && rows[4].data == (Bytes{0, 8, 2}));

    // dithering keeps the tone: white stays white, black black, mid grey about half
    std::vector<uint8_t> grey(64 * 64), dots;
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++)
            grey[y * 64 + x] = x < 16 ? 255 : x < 32 ? 0 : 128;
    Dither(grey, 64, 64, dots);
    int white = 0, black = 0, mid = 0;
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++)
            (x < 16 ? white : x < 32 ? black : mid) += dots[y * 64 + x];
    CHECK(white == 0);
    CHECK(black == 16 * 64);
    CHECK(mid > 32 * 64 * 2 / 5 && mid < 32 * 64 * 3 / 5);

    // a pale, flat picture is stretched to full black and white; a blank one stays blank
    std::vector<uint8_t> pale(32 * 32);
    for (int i = 0; i < 32 * 32; i++)
        pale[i] = (uint8_t)(120 + (i % 32) * 4);
    PrepareGrey(pale, 32, 32);
    CHECK(*std::min_element(pale.begin(), pale.end()) == 0);
    CHECK(*std::max_element(pale.begin(), pale.end()) == 255);
    std::vector<uint8_t> blank(16 * 16, 255);
    PrepareGrey(blank, 16, 16);
    CHECK(blank[0] == 255 && blank[255] == 255);
}

void TestSonos()
{
    // a household as GetZoneGroupState describes it: a room with a sub and a surround
    // (satellites), a grouped pair, a hidden member and a bridge
    std::string state =
        "<ZoneGroupState><ZoneGroups>"
        "<ZoneGroup Coordinator=\"RINCON_A\" ID=\"RINCON_A:1\">"
        "<ZoneGroupMember UUID=\"RINCON_A\" Location=\"http://10.0.0.5:1400/xml/device_description.xml\" "
        "ZoneName=\"Lounge &amp; Bar\" Invisible=\"0\">"
        "<Satellite UUID=\"RINCON_SUB\" Location=\"http://10.0.0.6:1400/xml/device_description.xml\" "
        "ZoneName=\"Sub\" Invisible=\"1\"/>"
        "</ZoneGroupMember></ZoneGroup>"
        "<ZoneGroup Coordinator=\"RINCON_K\" ID=\"RINCON_K:2\">"
        "<ZoneGroupMember UUID=\"RINCON_D\" Location=\"http://10.0.0.8:1401/xml/device_description.xml\" ZoneName=\"Dining\"/>"
        "<ZoneGroupMember UUID=\"RINCON_K\" Location=\"http://10.0.0.7:1400/xml/device_description.xml\" ZoneName=\"Kitchen\"/>"
        "<ZoneGroupMember UUID=\"RINCON_H\" Location=\"http://10.0.0.9:1400/xml/device_description.xml\" "
        "ZoneName=\"Hidden\" Invisible=\"1\"/>"
        "</ZoneGroup>"
        "<ZoneGroup Coordinator=\"RINCON_B\" ID=\"RINCON_B:3\">"
        "<ZoneGroupMember UUID=\"RINCON_B\" Location=\"http://10.0.0.10:1400/xml/device_description.xml\" "
        "ZoneName=\"BRIDGE\" IsZoneBridge=\"1\"/></ZoneGroup>"
        "</ZoneGroups></ZoneGroupState>";
    std::vector<RemoteDevice> rooms = sonos::ParseZoneGroupState(state);
    CHECK(rooms.size() == 3);
    if (rooms.size() == 3) {
        CHECK(rooms[0].name == "Dining" && rooms[0].host == "10.0.0.8" && rooms[0].port == 1401);
        // a grouped room plays through its coordinator
        CHECK(rooms[0].coordinatorUuid == "RINCON_K" && rooms[0].coordinatorHost == "10.0.0.7");
        CHECK(rooms[1].name == "Kitchen" && rooms[1].coordinatorHost == "10.0.0.7");
        CHECK(rooms[2].name == "Lounge & Bar" && rooms[2].uuid == "RINCON_A" && rooms[2].coordinatorUuid == "RINCON_A");
    }
    // the answer wraps the document escaped once, with namespace prefixes on the outside
    std::string answer = "<s:Envelope><s:Body><u:GetZoneGroupStateResponse><ZoneGroupState>&lt;ZoneGroupState"
        "&gt;&lt;/ZoneGroupState&gt;</ZoneGroupState></u:GetZoneGroupStateResponse></s:Body></s:Envelope>";
    CHECK(sonos::TagText(answer, "ZoneGroupState") == "<ZoneGroupState></ZoneGroupState>");
    CHECK(sonos::TagText("<a><RelTime>0:01:02</RelTime></a>", "RelTime") == "0:01:02");
    CHECK(sonos::TagText("<u:CurrentVolume>17</u:CurrentVolume>", "CurrentVolume") == "17");
    CHECK(sonos::TagText("<TrackURI/>", "TrackURI").empty());
    CHECK(sonos::XmlUnescape("&#233;&#x263A;&amp;x") == "\xc3\xa9\xe2\x98\xba&x");
    CHECK(sonos::ParseTime("1:02:03") == 3723000);
    CHECK(sonos::ParseTime("NOT_IMPLEMENTED") == 0);
    CHECK(sonos::FormatTime(3723999) == "1:02:03");
    std::string didl = sonos::TrackMetadata("http://h:1/a b.flac", "audio/flac", "Rock & Roll", "<Band>", "", "",
        125000);
    CHECK(didl.find("<dc:title>Rock &amp; Roll</dc:title>") != std::string::npos);
    CHECK(didl.find("<dc:creator>&lt;Band&gt;</dc:creator>") != std::string::npos);
    CHECK(didl.find("protocolInfo=\"http-get:*:audio/flac:*\" duration=\"0:02:05\"") != std::string::npos);
    CHECK(didl.find("upnp:album") == std::string::npos);
}

// an mDNS answer as a responder sends it, names compressed after their first mention
struct DnsWriter {
    std::vector<uint8_t> out = {0, 0, 0x84, 0x00, 0, 0, 0, 0, 0, 0, 0, 0};
    int answers = 0;
    std::map<std::string, size_t> names;

    void Name(const std::string& name)
    {
        // labels until a known suffix, then a pointer to it
        size_t start = 0;
        while (start < name.size()) {
            std::string rest = name.substr(start);
            if (names.count(rest)) {
                out.push_back((uint8_t)(0xC0 | names[rest] >> 8));
                out.push_back((uint8_t)names[rest]);
                return;
            }
            names[rest] = out.size();
            // the instance label "Lounge Room (2)" has spaces, never dots in these tests
            size_t dot = name.find('.', start);
            size_t end = dot == std::string::npos ? name.size() : dot;
            out.push_back((uint8_t)(end - start));
            out.insert(out.end(), name.begin() + start, name.begin() + end);
            start = end + 1;
            if (dot == std::string::npos)
                break;
        }
        out.push_back(0);
    }
    size_t Record(const std::string& name, int type)
    {
        Name(name);
        uint8_t fixed[] = {(uint8_t)(type >> 8), (uint8_t)type, 0x80, 0x01, 0, 0, 0x11, 0x94, 0, 0};
        out.insert(out.end(), fixed, fixed + sizeof(fixed));
        answers++;
        out[7] = (uint8_t)answers;
        return out.size();   // where the data starts
    }
    void Finish(size_t start)
    {
        size_t length = out.size() - start;
        out[start - 2] = (uint8_t)(length >> 8);
        out[start - 1] = (uint8_t)length;
    }
    void Ptr(const std::string& type, const std::string& instance)
    {
        size_t start = Record(type, 12);
        Name(instance);
        Finish(start);
    }
    void Srv(const std::string& instance, int port, const std::string& target)
    {
        size_t start = Record(instance, 33);
        uint8_t fixed[] = {0, 0, 0, 0, (uint8_t)(port >> 8), (uint8_t)port};
        out.insert(out.end(), fixed, fixed + sizeof(fixed));
        Name(target);
        Finish(start);
    }
    void Txt(const std::string& instance, const std::vector<std::string>& items)
    {
        size_t start = Record(instance, 16);
        for (const std::string& item : items) {
            out.push_back((uint8_t)item.size());
            out.insert(out.end(), item.begin(), item.end());
        }
        Finish(start);
    }
    void A(const std::string& host, uint8_t a, uint8_t b, uint8_t c, uint8_t d)
    {
        size_t start = Record(host, 1);
        uint8_t address[] = {a, b, c, d};
        out.insert(out.end(), address, address + 4);
        Finish(start);
    }
};

void TestSpeakers()
{
    // what the owner's network answers (two Sonos Amps, a Sonos Arc whose AirPlay name had to
    // become "Lounge Room (2)", a HomePod mini also called "Lounge Room", an iMac on two
    // addresses, a Chromecast Audio)
    mdns::Records records;
    {
        DnsWriter dns;
        dns.Ptr("_airplay._tcp.local", "Kitchen._airplay._tcp.local");
        dns.Srv("Kitchen._airplay._tcp.local", 7000, "Sonos-F0F6C19E2416.local");
        dns.Txt("Kitchen._airplay._tcp.local", {"deviceid=F0:F6:C1:9E:24:16", "features=0x445F8A00,0x801C340",
            "model=Amp", "manufacturer=Sonos"});
        dns.A("Sonos-F0F6C19E2416.local", 192, 168, 1, 96);
        CHECK(mdns::Parse(dns.out.data(), dns.out.size(), "192.168.1.96", records));
    }
    {
        DnsWriter dns;
        dns.Ptr("_airplay._tcp.local", "Lounge Room (2)._airplay._tcp.local");
        dns.Srv("Lounge Room (2)._airplay._tcp.local", 7000, "Sonos-804AF2779704.local");
        dns.Txt("Lounge Room (2)._airplay._tcp.local", {"deviceid=80:4A:F2:77:97:04",
            "features=0x445F8A00,0x801C340", "model=Arc", "manufacturer=Sonos"});
        // no A record: the answer's sender is the address
        CHECK(mdns::Parse(dns.out.data(), dns.out.size(), "192.168.1.135", records));
    }
    {
        DnsWriter dns;
        dns.Ptr("_airplay._tcp.local", "Lounge Room._airplay._tcp.local");
        dns.Srv("Lounge Room._airplay._tcp.local", 7000, "Lounge-Room.local");
        dns.Txt("Lounge Room._airplay._tcp.local", {"deviceid=FE:0E:58:6E:6A:51", "features=0x4A7FCA00,0x3C354BD0",
            "model=AudioAccessory5,1"});
        dns.A("Lounge-Room.local", 192, 168, 1, 62);
        CHECK(mdns::Parse(dns.out.data(), dns.out.size(), "192.168.1.62", records));
    }
    for (int i = 0; i < 2; i++) {
        DnsWriter dns;
        dns.Ptr("_airplay._tcp.local", "iMac._airplay._tcp.local");
        dns.Srv("iMac._airplay._tcp.local", 7000, "iMac-3.local");
        dns.Txt("iMac._airplay._tcp.local", {"deviceid=2E:FF:5A:26:2F:A2", "features=0x4A7FCFD5,0x38174FDE",
            "model=iMac21,1"});
        dns.A("iMac-3.local", 192, 168, 1, (uint8_t)(i ? 186 : 126));
        CHECK(mdns::Parse(dns.out.data(), dns.out.size(), i ? "192.168.1.186" : "192.168.1.126", records));
    }
    {
        DnsWriter dns;
        dns.Ptr("_googlecast._tcp.local", "Chromecast-Audio-fd1f._googlecast._tcp.local");
        dns.Srv("Chromecast-Audio-fd1f._googlecast._tcp.local", 8009, "fd1f1571.local");
        dns.Txt("Chromecast-Audio-fd1f._googlecast._tcp.local", {"id=fd1f1571ba5e6ddf236dd4bcfdc822a0",
            "md=Chromecast Audio", "fn=Great room", "ca=199172"});
        dns.A("fd1f1571.local", 192, 168, 1, 61);
        CHECK(mdns::Parse(dns.out.data(), dns.out.size(), "192.168.1.61", records));
    }
    // a question is not an answer
    std::vector<uint8_t> query = mdns::Query({{"_airplay._tcp.local", 12}});
    CHECK(!mdns::Parse(query.data(), query.size(), "192.168.1.2", records));
    CHECK(query.size() == 12 + 21 + 4 && query[5] == 1 && query[12] == 8);

    std::vector<mdns::Service> services = mdns::Collect(records, {"_airplay._tcp.local", "_googlecast._tcp.local"});
    CHECK(services.size() == 5);
    std::vector<RemoteDevice> network;
    for (const mdns::Service& service : services) {
        RemoteDevice device;
        bool ok = service.type == "_airplay._tcp.local" ? speakers::FromAirPlayService(service, device)
            : speakers::FromCastService(service, device);
        CHECK(ok);
        if (ok)
            network.push_back(device);
        if (service.instance == "Lounge Room (2)")
            CHECK(service.address == "192.168.1.135" && service.txt.at("model") == "Arc");
    }
    for (const RemoteDevice& device : network) {
        if (device.name == "Lounge Room") {
            CHECK(device.kind == RemoteDevice::kAirPlay && device.model == "HomePod mini" && device.host == "192.168.1.62");
            CHECK(device.uuid == "AIRPLAY_FE:0E:58:6E:6A:51" && (device.features & (1ull << 48)));
        }
        if (device.kind == RemoteDevice::kCast)
            CHECK(device.name == "Great room" && device.model == "Chromecast Audio" && device.port == 8009);
        if (device.name == "Kitchen")
            CHECK(device.sonosMade && speakers::KindLabel(device) == "Sonos Amp");
    }

    std::vector<RemoteDevice> rooms(3);
    rooms[0].name = "Kitchen";
    rooms[0].uuid = "RINCON_F0F6C19E241601400";
    rooms[0].host = "192.168.1.96";
    rooms[1].name = "Lounge Room";
    rooms[1].uuid = "RINCON_804AF277970401400";
    rooms[1].host = "192.168.1.135";
    rooms[2].name = "Bathroom Amp";
    rooms[2].uuid = "RINCON_F0F6C19B4F8A01400";
    rooms[2].host = "192.168.1.112";
    std::vector<RemoteDevice> merged = speakers::Merge(rooms, network);
    // the Sonos rooms once each (through Sonos), the HomePod, the iMac once, the Chromecast
    std::vector<std::string> names;
    for (const RemoteDevice& device : merged)
        names.push_back(device.name + "/" + speakers::KindLabel(device));
    std::vector<std::string> expected = {"Bathroom Amp/Sonos", "Great room/Chromecast Audio", "iMac/Mac",
        "Kitchen/Sonos", "Lounge Room/Sonos", "Lounge Room/HomePod mini"};
    CHECK(names == expected);
    // without the Sonos search's answer, the Sonos speakers are still there through AirPlay
    merged = speakers::Merge({}, network);
    CHECK(merged.size() == 5);
    // the AirPlay receiver of a Sonos speaker is known by its MAC address too (a room whose
    // Sonos address differs, as in a bonded set)
    rooms.resize(1);
    rooms[0].host = "192.168.1.200";
    merged = speakers::Merge(rooms, network);
    CHECK(merged.size() == 5);
    // a device offering Cast and AirPlay is listed through Cast
    RemoteDevice tv = network.back();
    tv.kind = RemoteDevice::kAirPlay;
    tv.uuid = "AIRPLAY_AA:BB:CC:DD:EE:FF";
    tv.deviceId = "AA:BB:CC:DD:EE:FF";
    network.push_back(tv);
    merged = speakers::Merge({}, network);
    CHECK(merged.size() == 5);
    CHECK(speakers::AppleModelName("AppleTV11,1") == "Apple TV" && speakers::AppleModelName("Foo").empty());
    // receivers that turn transient pairing away are not offered: the Apple TV (flags 0x644),
    // a Mac set to its Home's people (0x204); the HomePod (0x80404) and a Beam (0x404) are
    mdns::Service receiver;
    receiver.instance = "Lounge Room TV";
    receiver.address = "192.168.1.218";
    receiver.port = 7000;
    receiver.txt = {{"deviceid", "4A:35:7C:40:DB:99"}, {"features", "0x4A7FDFD5,0x3C177FDE"}, {"flags", "0x644"}};
    RemoteDevice refused;
    CHECK(!speakers::FromAirPlayService(receiver, refused));
    receiver.txt["flags"] = "0x204";
    CHECK(!speakers::FromAirPlayService(receiver, refused));
    receiver.txt["flags"] = "0x8";
    CHECK(!speakers::FromAirPlayService(receiver, refused));
    receiver.txt["flags"] = "0x80404";
    CHECK(speakers::FromAirPlayService(receiver, refused));
    receiver.txt["flags"] = "0x404";
    CHECK(speakers::FromAirPlayService(receiver, refused));
}

void TestPlist()
{
    plist::Value stream = plist::Value::Dict();
    std::string key(32, '\x07');
    stream.Set("audioFormat", plist::Value::Int(0x40000))
        .Set("shk", plist::Value::Data(key))
        .Set("isMedia", plist::Value::Bool(true))
        .Set("latency", plist::Value::Int(-5))
        .Set("rate", plist::Value::Real(44.1))
        .Set("name", plist::Value::String("Küche \xF0\x9F\x8E\xB5"));
    plist::Value root = plist::Value::Dict();
    root.Set("streams", plist::Value::Array().Add(stream));
    std::string data = plist::Write(root);
    CHECK(data.compare(0, 8, "bplist00") == 0);
    plist::Value back;
    CHECK(plist::Read(data, back));
    const plist::Value* streams = back.Get("streams");
    CHECK(streams && streams->type == plist::Value::kArray && streams->items.size() == 1);
    if (streams && streams->items.size() == 1) {
        const plist::Value& s = streams->items[0];
        CHECK(s.IntAt("audioFormat") == 0x40000 && s.IntAt("latency") == -5);
        CHECK(s.Get("shk") && s.Get("shk")->bytes == key && s.Get("shk")->type == plist::Value::kData);
        CHECK(s.Get("isMedia") && s.Get("isMedia")->boolean);
        CHECK(s.Get("rate") && std::fabs(s.Get("rate")->real - 44.1) < 1e-9);
        CHECK(s.Get("name") && s.Get("name")->bytes == "Küche \xF0\x9F\x8E\xB5");
    }
    // many objects: two-byte references
    plist::Value big = plist::Value::Array();
    for (int i = 0; i < 300; i++)
        big.Add(plist::Value::Int(i * 1000));
    CHECK(plist::Read(plist::Write(big), back) && back.items.size() == 300 && back.items[299].integer == 299000);
    CHECK(!plist::Read("bplist00", back) && !plist::Read(std::string(64, 'x'), back));
}

void TestCrypto()
{
    // RFC 8439 2.8.2
    uint8_t key[32], nonce[12] = {7, 0, 0, 0, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47};
    uint8_t aad[12] = {0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7};
    for (int i = 0; i < 32; i++)
        key[i] = (uint8_t)(0x80 + i);
    std::string text = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, "
        "sunscreen would be it.";
    std::vector<uint8_t> sealed(text.size()), opened(text.size());
    uint8_t tag[16];
    CHECK(crypto::Seal(key, nonce, aad, 12, reinterpret_cast<const uint8_t*>(text.data()), text.size(),
        sealed.data(), tag));
    CHECK(ToHex(netmd::Bytes(sealed.begin(), sealed.begin() + 16)) == "d31a8d34648e60db7b86afbc53ef7ec2");
    CHECK(ToHex(netmd::Bytes(tag, tag + 16)) == "1ae10b594f09e26a7e902ecbd0600691");
    CHECK(crypto::Open(key, nonce, aad, 12, sealed.data(), sealed.size(), tag, opened.data()));
    CHECK(std::string(opened.begin(), opened.end()) == text);
    tag[0] ^= 1;
    CHECK(!crypto::Open(key, nonce, aad, 12, sealed.data(), sealed.size(), tag, opened.data()));

    crypto::Bytes ikm(64);
    for (int i = 0; i < 64; i++)
        ikm[i] = (uint8_t)i;
    CHECK(ToHex(crypto::HkdfSha512(ikm, "Control-Salt", "Control-Write-Encryption-Key", 32))
        == "5a6cb19bcbe7d4df2dd8279f39562f7fae2dbf73eb5a4f98849c245c82b2fe96");

    // the RFC 5054 3072-bit group pair-setup uses
    crypto::Bytes prime = crypto::SrpClient::GroupPrime();
    CHECK(prime.size() == 384 && prime[0] == 0xFF && prime[8] == 0xC9 && prime[383] == 0xFF);
    crypto::SrpClient srp("Pair-Setup", "3939");
    CHECK(srp.PublicKey().size() == 384);
    CHECK(!srp.Compute(crypto::Bytes(16, 1), crypto::Bytes(384, 0)));   // B = 0 is refused
    CHECK(srp.Compute(crypto::Bytes(16, 1), crypto::Bytes(1, 2)));
    CHECK(srp.Proof().size() == 64 && srp.SessionKey().size() == 64 && !srp.Verify(crypto::Bytes(64, 0)));
}

void TestAirPlay()
{
    std::string big(300, 'k');
    std::string tlv = airplay::EncodeTlv({{6, "\x01"}, {3, big}, {7, ""}});
    CHECK(tlv.size() == 3 + 2 + 255 + 2 + 45 + 2);
    std::map<uint8_t, std::string> items = airplay::DecodeTlv(tlv);
    CHECK(items[6] == "\x01" && items[3] == big && items.count(7) && items[7].empty());

    // an uncompressed ALAC frame: 001 0000 000000000000 1 00 1, the frame count, the
    // samples big-endian, then 111 and padding
    int16_t samples[4] = {0x1234, -2, 0x0001, 0x7FFF};
    std::string frame = airplay::AlacFrame(samples, 2, 3);
    CHECK(frame.size() == 7 + 3 * 4 + 1);
    const uint8_t* f = reinterpret_cast<const uint8_t*>(frame.data());
    CHECK(f[0] == 0x20 && f[1] == 0x00 && f[2] == 0x12);
    CHECK(f[3] == 0x00 && f[4] == 0x00 && f[5] == 0x00 && f[6] == 0x06);   // 3 frames, then the first bit
    CHECK(f[7] == 0x24 && f[8] == 0x69 && f[9] == 0xFF && f[10] == 0xFC);  // 0x1234, 0xFFFE shifted by 1
    CHECK(f[frame.size() - 1] == 0xC0 && (f[frame.size() - 2] & 1) == 1);  // silence, then 111
    CHECK(airplay::VolumeToDb(0) == -144 && airplay::VolumeToDb(1) == 0 && airplay::VolumeToDb(0.5f) == -15);
    CHECK(airplay::DbToVolume(-144) == 0 && std::fabs(airplay::DbToVolume(-15) - 0.5f) < 1e-6);
    std::string dmap = airplay::DmapItem("A", "B", "");
    CHECK(dmap.compare(0, 4, "mlit") == 0 && dmap.size() == 8 + 9 + 9 + 8 && dmap.find("minm") == 8);
}

void TestCast()
{
    cast::Message message;
    message.destination = "transport-1";
    message.space = cast::kMedia;
    message.payload = "{\"type\":\"GET_STATUS\",\"requestId\":3}";
    std::string body = cast::Encode(message);
    CHECK(body.compare(0, 4, std::string("\x08\x00\x12\x08", 4)) == 0);   // version 0, then "sender-0"
    cast::Message back;
    CHECK(cast::Decode(body, back));
    CHECK(back.source == "sender-0" && back.destination == "transport-1" && back.space == cast::kMedia
        && back.payload == message.payload);
    // a long payload: a two-byte length
    message.payload = std::string(300, 'x');
    CHECK(cast::Decode(cast::Encode(message), back) && back.payload.size() == 300);
    CHECK(!cast::Decode(std::string("\x32\x05" "ab", 4), back));
}

void TestSharing()
{
    Library library(":memory:");
    std::string error;
    CHECK(library.Open(error));
    std::vector<Track> tracks(103);
    for (size_t i = 0; i < tracks.size(); ++i) {
        tracks[i].uri = "/private/music/" + std::to_string(i);
        tracks[i].artist = i == 0 ? "Search & Find" : "Artist";
        tracks[i].title = "Song " + std::to_string(i);
        tracks[i].album = "An album";
        tracks[i].durationMs = 360000;
    }
    auto ids = library.UpsertTracks(tracks, true);
    std::atomic<int> action{-1};
    std::atomic<int64_t> value{-1};
    Sharing server(library, [&] {
        return Sharing::Playback{"paused", ids.front(), 123, 360000, 0.5f, {}, {}};
    }, [&](Sharing::Action a, int64_t v, const std::string&) {
        action = a;
        value = v;
        return true;
    });
    CHECK(peer::LocalAddress("127.0.0.1"));
    CHECK(!peer::LocalAddress("0.0.0.0") && !peer::LocalAddress("other.invalid"));
    CHECK(Json::parse(peer::Announcement(peer::kPort))["instance"] == peer::Instance());
    peer::Stream song;
    song.id = peer::NewId();
    song.port = 31000;
    song.audio = "/amp/0123456789abcdef/1.flac";
    song.art = "/amp/0123456789abcdef/2.jpg";
    song.track.sizeBytes = 350000;
    song.track.title = "First café";
    song.start = 12000;
    song.play = false;
    std::atomic<bool> received{false};
    server.onStream = [&](const peer::Stream& incoming) {
        received = incoming.Base() == "http://127.0.0.1:31000" && incoming.id == song.id
            && incoming.track.title == song.track.title && incoming.art == song.art
            && incoming.start == 12000 && !incoming.play;
        return true;
    };
    CHECK(!server.Running());
    CHECK(server.Start(error, 0));
    std::string base = "http://127.0.0.1:" + std::to_string(server.Port());
    std::vector<std::string> auth{peer::kHeader};
    auto page = Http::Get(base + "/");
    CHECK(page.ok() && page.body.find("Amp Remote") != std::string::npos);
    CHECK(Http::Get(base + "/v1/state").status == 403);
    CHECK(Http::Get(base + "/v1/tracks", {peer::kHeader, "Host: other.invalid"}).status == 403);
    CHECK(Http::Post(base + "/v1/play", "", {peer::kHeader, "Origin: http://other.invalid"}).status == 403);
    CHECK(Http::Post(base + "/v1/play", "", {}).status == 403);
    CHECK(Http::Peer(base + "/v1/stream", {peer::kHeader, "X-Amp-Stream: " + song.Encode()}, true).status == 202);
    CHECK(received);
    for (auto path : {"/amp/0123456789abcdef/../file", "http://other.invalid/song", "/private/file"}) {
        song.audio = path;
        CHECK(Http::Peer(base + "/v1/stream", {peer::kHeader, "X-Amp-Stream: " + song.Encode()}, true).status == 400);
    }
    CHECK(Http::Peer(base + "/v1/stop", {peer::kHeader, "X-Amp-Current: old"}, true).status == 409);
    CHECK(Http::Get(base + "/v1/play", auth).status == 404);
    CHECK(action == -1);
    auto get = [&](const std::string& path) {
        auto response = Http::Get(base + "/v1/" + path, auth);
        CHECK(response.ok() && response.body.find("/private/") == std::string::npos);
        return Json::parse(response.body, nullptr, false);
    };
    Json state = get("state");
    CHECK(state["count"] == 103 && state["state"] == "paused" && state["positionMs"] == 123);
    CHECK(state["track"]["id"] == ids.front() && state["track"]["title"] == "Song 0");
    CHECK(get("tracks")["tracks"].size() == 100);
    CHECK(get("tracks?offset=100")["tracks"].size() == 3);
    CHECK(get("tracks?q=search+%26+find")["total"] == 1);
    CHECK(get("tracks?q=missing")["tracks"].empty());
    CHECK(Http::Get(base + "/v1/tracks?offset=-1", auth).status == 400);
    CHECK(Http::Get(base + "/v1/tracks?q=%ZZ", auth).status == 400);

    auto post = [&](const std::string& path) {
        return Http::Post(base + "/v1/" + path, "", auth).status;
    };
    CHECK(post("seek/360001") == 400);
    CHECK(post("volume/101") == 400);
    CHECK(post("play/1bad") == 400);
    CHECK(post("play/999999") == 404);
    CHECK(action == -1);
    CHECK(post("play/" + std::to_string(ids.back())) == 202 && action == Sharing::PlayTrack && value == ids.back());
    CHECK(post("queue/" + std::to_string(ids[1])) == 202 && action == Sharing::QueueTrack && value == ids[1]);
    CHECK(post("seek/12345") == 202 && action == Sharing::Seek && value == 12345);
    CHECK(post("volume/50") == 202 && action == Sharing::Volume && value == 50);
    CHECK(post("pause") == 202 && action == Sharing::Pause);
    CHECK(post("play") == 202 && action == Sharing::Play);
    CHECK(post("previous") == 202 && action == Sharing::Previous);
    CHECK(post("next") == 202 && action == Sharing::Next);
    CHECK(post("stop") == 202 && action == Sharing::StopPlayback);
    server.Stop();
    CHECK(!server.Running());
    CHECK(server.Start(error, 0));
    base = "http://127.0.0.1:" + std::to_string(server.Port());
    CHECK(Http::Get(base + "/v1/state", auth).ok());
    server.Stop();
}

void TestMediaServer()
{
    char folder[] = "/tmp/amp-media-XXXXXX";
    CHECK(mkdtemp(folder) != nullptr);
    std::string path = std::string(folder) + "/song.flac";
    {
        std::ofstream file(path, std::ios::binary);
        file << "fLaC0123456789";
    }
    CHECK(MediaServer::MimeTypeFor(path) == "audio/flac");
    CHECK(MediaServer::MimeTypeFor("x.aac") == "audio/aac");
    CHECK(MediaServer::MimeTypeFor("x.m4a") == "audio/mp4");
    MediaServer server;
    std::string error;
    CHECK(server.Start(error));
    std::string urlPath = server.Publish(path);
    CHECK(server.Publish(path) == urlPath);
    CHECK(urlPath.size() > 10 && urlPath.compare(urlPath.size() - 5, 5, ".flac") == 0);
    std::string base = "http://127.0.0.1:" + std::to_string(server.Port());
    std::string link = server.PublishFor(path, "127.0.0.1");
    CHECK(link != urlPath && Http::Peer(base + link, {"Range: bytes=0-3"}, false, 4).body == "fLaC");
    CHECK(Http::Peer(base + link, {}, false, 4).status == 0);
    CHECK(Http::Get(base + server.PublishFor(path, "192.0.2.4")).status == 404);
    server.Retire(link);
    CHECK(Http::Get(base + link).status == 404);
    HttpResponse whole = Http::Get(base + urlPath, {}, 5);
    CHECK(whole.status == 200 && whole.body == "fLaC0123456789" && whole.contentType == "audio/flac");
    HttpResponse range = Http::Get(base + urlPath, {"Range: bytes=4-7"}, 5);
    CHECK(range.status == 206 && range.body == "0123");
    HttpResponse tail = Http::Get(base + urlPath, {"Range: bytes=-3"}, 5);
    CHECK(tail.status == 206 && tail.body == "789");
    HttpResponse beyond = Http::Get(base + urlPath, {"Range: bytes=99-"}, 5);
    CHECK(beyond.status == 416);
    // nothing but what was published, and only under the token
    HttpResponse other = Http::Get(base + "/amp/0/1.flac", {}, 5);
    CHECK(other.status == 404);
    server.Stop();
    CHECK(!server.Running());
    unlink(path.c_str());
    rmdir(folder);
}

int main()
{
    TestDes();
    TestTitles();
    TestResampler();
    TestProtocol();
    TestMusicAssistantDataRemoved();
    TestImageCacheDropsServerArt();
    TestAlbumIdsAcrossRebuild();
    TestTagStream();
    TestMp4();
    TestScanner();
    TestArtistLinks();
    TestNiimbot();
    TestSonos();
    TestSpeakers();
    TestPlist();
    TestCrypto();
    TestAirPlay();
    TestCast();
    TestMediaServer();
    TestSharing();
    if (gFailures) {
        fprintf(stderr, "%d check(s) failed\n", gFailures);
        return 1;
    }
    printf("all core tests passed\n");
    return 0;
}
