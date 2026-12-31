#include "RoundView.h"
#include "App.h"
#include "Icons.h"
#include "Theme.h"
#include <GradientLinear.h>
#include <Window.h>
#include <WindowScreen.h>
#include <algorithm>
#include <cmath>

namespace amp {
namespace {
const rgb_color kWhite = Rgb(255, 255, 255);
const rgb_color kMint = Rgb(131, 237, 211);
const rgb_color kInk = Rgb(10, 28, 37);
const rgb_color kSoft = Rgb(220, 232, 240);
}

RoundView::RoundView()
    : BView("Round player", B_WILL_DRAW | B_FULL_UPDATE_ON_RESIZE | B_NAVIGABLE)
{
    SetViewColor(B_TRANSPARENT_COLOR);
}

void RoundView::SetTrack(const BString& title, const BString& artist, const BString& album,
    const ArtRequest& art, PlayerState state)
{
    fTitle = title;
    fArtist = artist;
    fAlbum = album;
    fArt = art;
    fState = state;
    if (fPressed == Progress)
        fPressed = None;
    Invalidate();
}

void RoundView::Status(const char* text)
{
    fStatus = text ? text : "";
    if (fState == kStopped && !fRemote)
        Invalidate();
}

void RoundView::ArtworkChanged(const char* key)
{
    if (fArt.key == key && !fRemote)
        Invalidate();
}

void RoundView::SetProgress(int64 position, int64 duration)
{
    // Follow MediaPlayer's full-screen convention. Leave idle behaviour alone
    // whenever playback pauses or another window is in front.
    if (fState == kPlaying && Window()->IsActive() && idle_time() > 10000000) {
        BPoint pointer;
        uint32 buttons;
        GetMouse(&pointer, &buttons, false);
        if (!buttons && Bounds().Contains(pointer)) {
            ConvertToScreen(&pointer);
            set_mouse_position((int32)pointer.x, (int32)pointer.y);
        }
    }
    bool changed = fDuration != duration || fPosition != position;
    fDuration = std::max<int64>(0, duration);
    fPosition = std::clamp<int64>(position, 0, fDuration);
    if (!fRemote && changed)
        Invalidate(Box(270, 309, 436, 66));
}

void RoundView::Reset()
{
    fRemote = false;
    fPressed = None;
    Invalidate();
}

// The Waveshare's design diameter is 540 logical units at 2x. Keep the entire
// hit area, including the bottom corners of the outer buttons, inside the bezel.
float RoundView::ScaleFactor() const
{
    return std::min(Bounds().Width() + 1, Bounds().Height() + 1) / 540;
}

BRect RoundView::Box(float x, float y, float width, float height) const
{
    float s = ScaleFactor();
    BPoint center(Bounds().Width() / 2 + (x - 270) * s, Bounds().Height() / 2 + (y - 270) * s);
    return BRect(center.x - width * s / 2, center.y - height * s / 2,
        center.x + width * s / 2, center.y + height * s / 2);
}

BRect RoundView::Target(Button button) const
{
    switch (button) {
        case Previous: return Box(152, 399, 84, 84);
        case Play: return Box(270, 399, 100, 100);
        case Next: return Box(388, 399, 84, 84);
        case Progress: return Box(270, 296, 410, 48);
        case Remote: return Box(270, 486, 146, 46);
        case Enable: return Box(270, 314, 234, 54);
        case Desktop: return Box(189, 386, 146, 48);
        case Scan: return Box(351, 386, 146, 48);
        case Done: return Box(270, 460, 146, 48);
        default: return BRect();
    }
}

RoundView::Button RoundView::Hit(BPoint point) const
{
    if (fRemote) {
        for (Button b : {Enable, Desktop, Scan, Done})
            if (Target(b).Contains(point))
                return b;
    } else {
        for (Button b : {Remote, Play, Previous, Next, Progress})
            if (Target(b).Contains(point) && (b != Progress || fDuration > 0))
                return b;
    }
    return None;
}

void RoundView::Label(BString text, BRect box, float size, bool bold, rgb_color color)
{
    BFont font(bold ? be_bold_font : be_plain_font);
    float preferred = size * ScaleFactor();
    font.SetSize(preferred);
    float width = font.StringWidth(text.String());
    if (width > box.Width()) {
        font.SetSize(preferred * std::max(0.72f, box.Width() / width));
        font.TruncateString(&text, B_TRUNCATE_END, box.Width());
    }
    font_height metrics;
    font.GetHeight(&metrics);
    BPoint pen = BPoint((box.left + box.right) / 2, (box.top + box.bottom) / 2);
    pen.x -= font.StringWidth(text.String()) / 2;
    pen.y += (metrics.ascent - metrics.descent) / 2;
    SetFont(&font);
    SetDrawingMode(B_OP_OVER);
    SetHighColor(color);
    DrawString(text.String(), pen);
    SetDrawingMode(B_OP_COPY);
}

void RoundView::Pill(Button button, const char* text, bool primary)
{
    BRect box = Target(button);
    SetHighColor(button == fPressed ? kWhite : primary ? kMint : Rgb(45, 64, 78));
    FillRoundRect(box, box.Height() / 2, box.Height() / 2);
    Label(text, box.InsetByCopy(8, 0), 19, true, primary || button == fPressed ? kInk : kWhite);
}

void RoundView::DrawRemote()
{
    bool enabled = App()->Remote().Running();
    Label("Amp Remote", Box(270, 94, 330, 44), 35, true, kWhite);
    if (enabled) {
        Label(fAddress.c_str(), Box(270, 155, 430, 36), 26, true, kWhite);
        BString name("Choose ");
        name << peer::Name().c_str() << " in Amp";
        Label(name, Box(270, 209, 460, 38), 27, true, kMint);
        Label("or open the address in a browser", Box(270, 250, 440, 32), 20, false, kSoft);
    } else {
        Label("Anyone on this network can browse", Box(270, 161, 430, 32), 22, false, kWhite);
        Label("your library and control playback.", Box(270, 195, 456, 32), 22, false, kWhite);
        Label(fError.empty() ? "Use only on a trusted network" : fError.c_str(),
            Box(270, 248, 440, 32), 20, false, kMint);
    }
    Pill(Enable, enabled ? "Stop sharing" : "Start sharing", !enabled);
    Pill(Desktop, "Desktop");
    Pill(Scan, "Rescan");
    Pill(Done, "Done");
}

void RoundView::DrawTitle()
{
    BFont font(be_bold_font);
    font.SetSize(31 * ScaleFactor());
    // Above the centre line the available chord shortens quickly. Balance
    // the two lines by their share of the width at each height.
    if (font.StringWidth(fTitle.String()) > 414 * ScaleFactor()) {
        int32 split = -1;
        float best = B_SIZE_UNLIMITED;
        for (int32 i = fTitle.FindFirst(' '); i > 0 && i < 512; i = fTitle.FindFirst(' ', i + 1)) {
            float a = font.StringWidth(fTitle.String(), i) / 348;
            float b = font.StringWidth(fTitle.String() + i + 1) / 424;
            if (std::max(a, b) < best) {
                best = std::max(a, b);
                split = i;
            }
            if (a > b)
                break;
        }
        if (split > 0) {
            Label(BString(fTitle.String(), split), Box(270, 110, 348, 40), 34, true, kWhite);
            Label(fTitle.String() + split + 1, Box(270, 153, 424, 40), 34, true, kWhite);
            return;
        }
    }
    Label(fTitle.IsEmpty() ? "Untitled" : fTitle.String(), Box(270, 153, 414, 50), 40, true, kWhite);
}

void RoundView::Draw(BRect)
{
    SetDrawingMode(B_OP_COPY);
    SetHighColor(0, 0, 0);
    FillRect(Bounds());
    float s = ScaleFactor();
    BRect face = Box(270, 270, 540, 540);
    auto cover = fRemote ? nullptr : App()->Art().Backdrop(fArt);
    if (cover) {
        BRect source = cover->Bounds();
        float crop = (source.Width() - source.Height()) / 2;
        source.InsetBy(std::max(crop, 0.f), std::max(-crop, 0.f));
        DrawBitmap(cover.get(), source, face, B_FILTER_BITMAP_BILINEAR);
        BGradientLinear shade(face.LeftTop(), face.LeftBottom());
        shade.AddColor(Rgb(4, 10, 18, 12), 0);
        shade.AddColor(Rgb(4, 10, 18, 153), 49);
        shade.AddColor(Rgb(4, 10, 18, 181), 139);
        shade.AddColor(Rgb(4, 10, 18, 216), 255);
        SetDrawingMode(B_OP_ALPHA);
        SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_OVERLAY);
        FillRect(face, shade);
        SetDrawingMode(B_OP_COPY);
    } else
        FillVerticalGradient(this, face, Rgb(34, 81, 98), Rgb(7, 14, 26));
    if (fRemote) {
        DrawRemote();
        return;
    }

    bool idle = fState == kStopped;
    if (idle) {
        size_t count = App()->GetLibrary().IndexedTrackCount();
        BString summary;
        summary.SetToFormat("%zu %s", count, count == 1 ? "song" : "songs");
        Label("Amp", Box(270, 143, 380, 70), 58, true, kWhite);
        Label(count ? summary.String() : "Your library is empty", Box(270, 211, 444, 36), 28, true, kMint);
        Label(fStatus.IsEmpty() ? (count ? "Press play to start" : "Add a folder in Settings") : fStatus.String(),
            Box(270, 252, 454, 30), 21, false, kSoft);
    } else {
        DrawTitle();
        Label(fArtist.IsEmpty() ? "Unknown artist" : fArtist.String(), Box(270, 207, 462, 40), 30, true, kWhite);
        Label(fAlbum.IsEmpty() ? "Unknown album" : fAlbum.String(), Box(270, 249, 468, 34), 25, false, kSoft);
    }

    int64 position = fPressed == Progress ? fSeek : fPosition;
    BRect bar = Box(270, 296, 390, 7);
    SetHighColor(114, 129, 140);
    FillRoundRect(bar, 3 * s, 3 * s);
    if (fDuration > 0) {
        bar.right = bar.left + bar.Width() * position / fDuration;
        SetHighColor(kMint);
        if (bar.Width() > 6 * s)
            FillRoundRect(bar, 3 * s, 3 * s);
        FillEllipse(BPoint(bar.right, (bar.bottom + bar.top) / 2), 8 * s, 8 * s);
    }
    Label(position ? FormatDuration(position).c_str() : "0:00", Box(118, 325, 96, 28), 20, true, kWhite);
    Label(fDuration ? FormatDuration(fDuration).c_str() : "–:––", Box(422, 325, 96, 28), 20, true, kWhite);

    for (Button b : {Previous, Play, Next}) {
        BRect box = Target(b);
        SetDrawingMode(B_OP_ALPHA);
        SetHighColor(b == fPressed ? kMint : b == Play ? kWhite : Rgb(10, 20, 30, 164));
        FillEllipse(box);
        SetDrawingMode(B_OP_COPY);
        bool pause = fState == kPlaying;
        if (icons::Available()) {
            icons::Icon icon = b == Previous ? icons::kPrevious : b == Next ? icons::kNext
                : pause ? icons::kPause : icons::kPlay;
            if (b == Play && !pause)
                box.OffsetBy(3 * s, 0);
            icons::Draw(this, icon, box, (b == Play ? 46 : 36) * s, b == Play || fPressed == b ? kInk : kWhite);
        } else
            Label(b == Previous ? "Prev" : b == Next ? "Next" : pause ? "Pause" : "Play",
                box, 20, true, b == Play || fPressed == b ? kInk : kWhite);
    }
    Pill(Remote, App()->Remote().Running() ? "Remote on" : "Remote");
}

void RoundView::Scrub(BPoint where)
{
    BRect bar = Box(270, 296, 390, 7);
    fSeek = (int64)(std::clamp((where.x - bar.left) / bar.Width(), 0.f, 1.f) * fDuration);
    Invalidate(Box(270, 309, 436, 66));
}

void RoundView::MouseDown(BPoint where)
{
    fPressed = Hit(where);
    if (fPressed == None)
        return;
    SetMouseEventMask(B_POINTER_EVENTS, B_LOCK_WINDOW_FOCUS);
    if (fPressed == Progress)
        Scrub(where);
    else
        Invalidate(Target(fPressed));
}

void RoundView::MouseMoved(BPoint where, uint32, const BMessage*)
{
    if (fPressed == Progress)
        Scrub(where);
}

void RoundView::MouseUp(BPoint where)
{
    Button b = fPressed;
    fPressed = None;
    if (b == None)
        return;
    Invalidate(Target(b));
    if (b != Progress && Hit(where) != b)
        return;
    Sharing& remote = App()->Remote();
    switch (b) {
        case Previous: Window()->PostMessage(kMsgPrevious); break;
        case Next: Window()->PostMessage(kMsgNext); break;
        case Play: Window()->PostMessage(kMsgPlayPause); break;
        case Progress: {
            Scrub(where);
            fPosition = fSeek;
            BMessage seek(kMsgSeek);
            seek.AddInt64("position", fSeek);
            Window()->PostMessage(&seek);
            break;
        }
        case Remote:
            fRemote = true;
            if (remote.Running())
                fAddress = remote.Address();
            Invalidate();
            break;
        case Enable:
            fError.clear();
            if (remote.Running()) {
                remote.Stop();
                App()->GetPlayer().StopReceiving();
            } else if (remote.Start(fError))
                fAddress = remote.Address();
            Invalidate();
            break;
        case Scan: be_app->PostMessage(kMsgRescan); Reset(); break;
        case Desktop: Window()->PostMessage(kMsgRound); break;
        case Done: Reset(); break;
        default: break;
    }
}

void RoundView::KeyDown(const char* bytes, int32 length)
{
    if (length == 1 && bytes[0] == B_ESCAPE) {
        if (fRemote)
            Reset();
        else
            Window()->PostMessage(kMsgRound);
    } else if (length == 1 && bytes[0] == ' ')
        Window()->PostMessage(kMsgPlayPause);
    else
        BView::KeyDown(bytes, length);
}

} // namespace amp
