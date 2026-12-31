#include "MainWindow.h"
// Amp keeps its own copy of the header-only Mobile Kit: the SDKs it is built with may
// carry an older one (or none), and it uses the version 2 materials.
#include "compat/MobileKit.h"

#include "App.h"
#include "NameDialog.h"
#include "RoundView.h"
#include "SettingsWindow.h"
#include "Theme.h"
#include "core/ArtistLinks.h"
#include "core/Speakers.h"
#include "player/RemoteOutput.h"
#include <Alert.h>
#include <LayoutBuilder.h>
#include <MenuBar.h>
#include <MenuItem.h>
#include <MessageRunner.h>
#include <Screen.h>
#include <ScrollView.h>
#include <Url.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <thread>

namespace amp {

namespace {
const uint32 kMsgAbout = 'abou';
const uint32 kMsgReloadNow = 'rlnw';
const uint32 kMsgActivityExpired = 'acex';   // "id": a finished activity leaves the display
const uint32 kMsgSelectNowPlaying = 'slnp';  // "track": selected once the shown list is laid out
const uint32 kMsgCancelOutput = 'cnou';      // the display's ✕ while a speaker connects
}

namespace mk = BMobileKit;

namespace {
// the touch presentation's commands
const uint32 kMsgMobileSeek = 'mSek';     // "fraction": a drag along the display's scrubber ended
const uint32 kMsgMobileCover = 'mNow';    // the display's cover or the stage: shows or hides the stage
const uint32 kMsgMobileVolume = 'mVol';
const uint32 kMsgMobileTab = 'mTab';      // "index" into kMobileTabs
const uint32 kMsgMobileBack = 'mBck';
const uint32 kMsgMobileSearch = 'mSrc';

struct MobileTab {
    const char* source;
    const char* label;
};
// "playlists" is the touch library's own source: the playlists as tiles
const MobileTab kMobileTabs[] = {
    {"playlists", "Playlists"},
    {"music", "Songs"},
    {"artists", "Artists"},
    {"albums", "Albums"},
    {"minidisc", "MiniDisc"},
};
const int32 kMobileTabCount = 5;

void SetShown(BView* view, bool shown)
{
    // Hide() and Show() nest: only change a view that is not already as wanted
    if (view->IsHidden(view) == shown) {
        if (shown)
            view->Show();
        else
            view->Hide();
    }
}
}

// The output button in the touch bar, right of the volume: a metal button with the
// screen-and-triangle glyph, blue while a speaker plays, a spinner while one connects.
class MobileOutputButton : public BView {
public:
    MobileOutputButton() : BView("output", B_WILL_DRAW | B_FULL_UPDATE_ON_RESIZE)
    {
        SetViewColor(B_TRANSPARENT_COLOR);
        float size = mk::TargetSize();
        SetExplicitMinSize(BSize(ceilf(size * 0.9f), size));
        SetExplicitMaxSize(BSize(ceilf(size * 0.9f), B_SIZE_UNSET));
    }

    ~MobileOutputButton() override { delete fSpin; }

    void SetOutput(OutputState state)
    {
        if (state == fState)
            return;
        fState = state;
        if (state == kOutputConnecting && !fSpin && Window()) {
            BMessage spin('mSpn');
            fSpin = new BMessageRunner(BMessenger(this), &spin, output::kSpinnerFrame);
        } else if (state != kOutputConnecting) {
            delete fSpin;
            fSpin = nullptr;
        }
        Invalidate();
    }

    void MessageReceived(BMessage* message) override
    {
        if (message->what == 'mSpn') {
            fPhase = (fPhase + 1) % 12;
            Invalidate();
            return;
        }
        BView::MessageReceived(message);
    }

    void Draw(BRect update) override
    {
        const mk::Skin& skin = mk::CurrentSkin();
        mk::FillBarBehind(this, update);
        BRect plate = Plate();
        mk::DrawPlate(this, plate, ceilf(plate.Height() / 6), fPressed ? skin.pressedTop : skin.controlTop,
            fPressed ? skin.pressedBottom : skin.controlBottom);
        float side = floorf(plate.Height() * 0.56f);
        BRect glyph(0, 0, side, side);
        glyph.OffsetTo(floorf((plate.left + plate.right - side) / 2), floorf((plate.top + plate.bottom - side) / 2));
        if (fState == kOutputConnecting) {
            output::DrawSpinner(this, glyph, fPhase, skin.controlText);
            return;
        }
        // cut into the metal like the kit's glyphs: the emboss one pixel below
        output::DrawGlyph(this, glyph.OffsetByCopy(0, 1), skin.controlEmboss);
        output::DrawGlyph(this, glyph, fState == kOutputRemote ? output::ActiveColor() : skin.controlText);
    }

    void MouseDown(BPoint where) override
    {
        fPressed = true;
        Invalidate();
        SetMouseEventMask(B_POINTER_EVENTS, B_LOCK_WINDOW_FOCUS);
        BMessage message(kMsgShowOutputs);
        message.AddRect("where", ConvertToScreen(Plate()));
        Window()->PostMessage(&message);
    }

    void MouseUp(BPoint where) override
    {
        fPressed = false;
        Invalidate();
    }

private:
    BRect Plate() const
    {
        BRect plate = mk::VisibleRect(Bounds());
        return plate.InsetByCopy(2, 0);
    }

    OutputState fState = kOutputLocal;
    bool fPressed = false;
    int fPhase = 0;
    BMessageRunner* fSpin = nullptr;
};

// The touch bar's display, with the desktop display's progress bar: a slim rounded groove,
// the part played filled and a round playhead knob, in the touch LCD's colours.
class MobileDisplay : public mk::NowPlayingDisplay {
public:
    MobileDisplay() : mk::NowPlayingDisplay("display") {}

protected:
    void DrawScrubber(BRect track, float fraction) override
    {
        const mk::Skin& skin = mk::CurrentSkin();
        // the desktop's five-pixel groove and eleven-pixel knob, grown with the font
        float size = be_plain_font->Size();
        float thickness = std::max(5.0f, roundf(size * 0.42f));
        float knobSize = std::max(11.0f, roundf(size * 0.92f));
        float radius = floorf(knobSize / 2);
        float cy = floorf((track.top + track.bottom) / 2);
        BRect bar(track.left, cy - floorf(thickness / 2), track.right, cy - floorf(thickness / 2) + thickness - 1);
        float ends = bar.Height() / 2; // round ends: no larger (app_server overshoots, #6)
        rgb_color groove = mk::MixColors(skin.displayBottom, skin.trackTop, 0.45f);
        SetHighColor(groove);
        FillRoundRect(bar, ends, ends);
        SetHighColor(mk::MixColors(groove, Rgb(0, 0, 0), 0.22f));
        StrokeLine(BPoint(bar.left + 2, bar.top), BPoint(bar.right - 2, bar.top)); // inner shadow
        float knobX = floorf(bar.left + radius + (bar.Width() - 2 * radius) * fraction);
        if (knobX > bar.left + 2) {
            BRect done(bar.left, bar.top, knobX, bar.bottom);
            BGradientLinear fill(done.LeftTop(), done.LeftBottom());
            fill.AddColor(mk::MixColors(skin.trackFill, Rgb(255, 255, 255), 0.12f), 0);
            fill.AddColor(skin.trackFill, 255);
            FillRoundRect(done, ends, ends, fill);
        }
        SetHighColor(mk::MixColors(skin.displayBorder, Rgb(0, 0, 0), 0.1f));
        StrokeRoundRect(bar, ends, ends);
        BRect knob(knobX - radius, cy - radius, knobX - radius + knobSize - 1, cy - radius + knobSize - 1);
        SetDrawingMode(B_OP_ALPHA);
        SetHighColor(0, 0, 0, 55);
        FillEllipse(knob.OffsetByCopy(0, 1));
        SetDrawingMode(B_OP_COPY);
        BGradientLinear gradient(knob.LeftTop(), knob.LeftBottom());
        gradient.AddColor(skin.knobTop, 0);
        gradient.AddColor(skin.knobBottom, 255);
        FillEllipse(knob, gradient);
        SetHighColor(mk::MixColors(skin.displayText, skin.displayBorder, 0.45f));
        StrokeEllipse(knob);
    }
};

// The playing song's cover on a black stage, standing on its reflection.
class NowPlayingCover : public BView {
public:
    NowPlayingCover() : BView("now-playing-cover", B_WILL_DRAW | B_FULL_UPDATE_ON_RESIZE)
    {
        SetExplicitMinSize(BSize(0, 0));
        SetViewColor(B_TRANSPARENT_COLOR);
    }

    void SetTrack(const ArtRequest& art, const BString& title, const BString& artist, const BString& album)
    {
        fArt = art;
        fTitle = title;
        fArtist = artist;
        fAlbum = album;
        Invalidate();
    }

    void Draw(BRect update) override
    {
        const mk::Skin& skin = mk::CurrentSkin();
        SetHighColor(skin.stage);
        FillRect(update);
        BRect area = Bounds();
        float margin = mk::TargetSize() * 0.6f;
        // the artist, the song and the album above the cover, as the iPod's Now Playing has them
        BFont titleFont(be_bold_font);
        titleFont.SetSize(be_plain_font->Size() * 1.5f);
        BFont lineFont(be_plain_font);
        lineFont.SetSize(be_plain_font->Size() * 1.2f);
        font_height titleHeight, lineHeight;
        titleFont.GetHeight(&titleHeight);
        lineFont.GetHeight(&lineHeight);
        float titleLine = ceilf((titleHeight.ascent + titleHeight.descent) * 1.25f);
        float otherLine = ceilf((lineHeight.ascent + lineHeight.descent) * 1.3f);
        bool details = !fTitle.IsEmpty();
        float text = details ? otherLine * 2 + titleLine + margin * 0.5f : 0;
        // the details, the cover and a quarter of its height of reflection fit between the margins
        float side = std::max(0.0f, std::min(area.Width() - 2 * margin, (area.Height() - 2 * margin - text) / 1.25f));
        if (side < 8)
            return;
        BRect cover(0, 0, side - 1, side - 1);
        cover.OffsetTo(floorf((area.Width() - side) / 2), floorf((area.Height() - side * 1.25f - text) / 2 + text));
        if (details) {
            float top = cover.top - text;
            BRect lines(area.left + margin, top, area.right - margin, top + otherLine);
            SetDrawingMode(B_OP_OVER);
            SetLowColor(skin.stage);
            rgb_color secondary = mk::MixColors(skin.stage, Rgb(255, 255, 255), 0.62f);
            DrawLine(fArtist, lines, lineFont, lineHeight, secondary);
            lines.OffsetBy(0, otherLine);
            lines.bottom = lines.top + titleLine;
            DrawLine(fTitle, lines, titleFont, titleHeight, Rgb(255, 255, 255));
            lines.OffsetBy(0, titleLine);
            lines.bottom = lines.top + otherLine;
            DrawLine(fAlbum, lines, lineFont, lineHeight, secondary);
            SetDrawingMode(B_OP_COPY);
        }
        int size = std::min(1024, (int)side);
        BBitmap* bitmap = fArt.key.empty() ? nullptr : App()->Art().Get(fArt.key, size, &fArt);
        if (bitmap == nullptr) {
            DrawArtPlaceholder(this, cover);
            return;
        }
        BRect shown = FittedRect(bitmap, cover);
        shown.OffsetBy(0, cover.bottom - shown.bottom); // stands on the floor
        DrawBitmap(bitmap, bitmap->Bounds(), shown, B_FILTER_BITMAP_BILINEAR);
        mk::DrawReflection(this, bitmap, shown, side * 0.25f, skin.stage);
    }

    void MouseUp(BPoint where) override
    {
        if (Bounds().Contains(where))
            Window()->PostMessage(kMsgMobileCover);
    }

private:
    void DrawLine(const BString& text, BRect rect, const BFont& font, const font_height& height, rgb_color color)
    {
        if (text.IsEmpty())
            return;
        BString shown(text);
        font.TruncateString(&shown, B_TRUNCATE_END, rect.Width());
        SetFont(&font);
        SetHighColor(color);
        float width = font.StringWidth(shown.String());
        DrawString(shown.String(), BPoint(floorf(rect.left + (rect.Width() - width) / 2),
            floorf((rect.top + rect.bottom - height.ascent - height.descent) / 2 + height.ascent)));
    }

    ArtRequest fArt;
    BString fTitle, fArtist, fAlbum;
};

MainWindow::MainWindow(BRect frame)
    : BWindow(frame, "Amp", B_TITLED_WINDOW, B_ASYNCHRONOUS_CONTROLS | B_AUTO_UPDATE_SIZE_LIMITS | B_QUIT_ON_WINDOW_CLOSE)
{
    SettingsData settings = App()->GetSettings().Get();
    fViewMode = settings.viewMode;
    fPlaylistViewMode = settings.playlistViewMode;
    fSource = settings.selectedSource;
    // a playlist or the MiniDisc is not opened at start, nor a source that is gone
    if (fSource != "artists" && fSource != "albums")
        fSource = "music";

    fToolbar = new ToolbarView();
    fSidebar = new SidebarView();
    fStatus = new StatusBarView();
    fTrackList = new TrackListView("tracks");
    fGrid = new AlbumGridView();
    fArtists = new ArtistsView();
    fMiniDiscView = new MiniDiscView();
    BScrollView* trackScroll = new BScrollView("track-scroll", fTrackList, 0, false, true, B_NO_BORDER);
    // the column header is a sibling above the scroll view: it never scrolls
    BView* listPane = new BView("list-pane", 0);
    BLayoutBuilder::Group<>(listPane, B_VERTICAL, 0)
        .Add(fTrackList->HeaderView())
        .Add(trackScroll);
    BScrollView* gridScroll = new BScrollView("grid-scroll", fGrid, 0, false, true, B_NO_BORDER);
    BScrollView* sidebarScroll = new BScrollView("sidebar-scroll", fSidebar, 0, false, true, B_NO_BORDER);
    fContent = new BView("content", 0);
    fCards = new BCardLayout();
    fContent->SetLayout(fCards);
    fCards->AddView(listPane);
    fCards->AddView(gridScroll);
    fCards->AddView(fArtists);
    fCards->AddView(fMiniDiscView);
    fSplit = new BSplitView(B_HORIZONTAL, 0);
    fSplit->AddChild(sidebarScroll, 0.0f);
    fSplit->AddChild(fContent, 1.0f);
    fSplit->SetCollapsible(0, false);
    fSplit->SetCollapsible(1, false);
    float sidebarWidth = std::max(200, std::min(420, settings.sidebarWidth));
    fSplit->SetItemWeight(0, sidebarWidth, false);
    fSplit->SetItemWeight(1, frame.Width() - sidebarWidth, true);
    // the touch presentation's bars, hidden on the desktop
    fMobileTop = new mk::MetalBar("mobile-top", mk::B_MOBILE_TOP_BAR);
    fMobileTransport = new mk::SegmentedControl("transport", nullptr, true);
    fMobileTransport->AddSegment(nullptr, mk::B_GLYPH_PREVIOUS, new BMessage(kMsgPrevious));
    fMobileTransport->AddSegment(nullptr, mk::B_GLYPH_PLAY, new BMessage(kMsgPlayPause));
    fMobileTransport->AddSegment(nullptr, mk::B_GLYPH_NEXT, new BMessage(kMsgNext));
    fMobileDisplay = new MobileDisplay();
    fMobileDisplay->SetIdleText("Amp");
    fMobileDisplay->SetMessage(mk::NowPlayingDisplay::B_DISPLAY_SEEK, new BMessage(kMsgMobileSeek));
    fMobileDisplay->SetMessage(mk::NowPlayingDisplay::B_DISPLAY_ARTWORK, new BMessage(kMsgMobileCover));
    fMobileDisplay->SetMessage(mk::NowPlayingDisplay::B_DISPLAY_REPEAT, new BMessage(kMsgToggleRepeat));
    fMobileDisplay->SetMessage(mk::NowPlayingDisplay::B_DISPLAY_SHUFFLE, new BMessage(kMsgToggleShuffle));
    fMobileDisplay->SetShuffle(settings.shuffle);
    fMobileDisplay->SetRepeat(settings.repeat);
    fMobileVolume = new mk::MetalSlider("volume", new BMessage(kMsgMobileVolume));
    fMobileVolume->SetModificationMessage(new BMessage(kMsgMobileVolume));
    fMobileVolume->SetValue((int32)(settings.volume * 1000));
    fMobileOutput = new MobileOutputButton();
    // The transport on the left and the volume with the output button on the right take
    // equal room, so the display stays centred. The layout shares the bar out by weight:
    // each side gets two thirds of the display's width until the volume has the slider's
    // full width (a short slider is hard to drag), and the display takes the rest.
    float output = fMobileOutput->ExplicitMinSize().width;
    float topSideMin = std::max(fMobileTransport->MinSize().width, ceilf(mk::TargetSize() * 3) + output);
    float topSideMax = std::max(topSideMin, fMobileVolume->MaxSize().width + output);
    BGroupLayout* transport;
    BGroupLayout* trailing;
    BLayoutBuilder::Group<>(fMobileTop->GroupLayout())
        .AddGroup(B_HORIZONTAL, 0)
            .GetLayout(&transport)
            .Add(fMobileTransport)
            .AddGlue()
        .End()
        .Add(fMobileDisplay, 1.5f)
        .AddGroup(B_HORIZONTAL, 0)
            .GetLayout(&trailing)
            .Add(fMobileVolume)
            .Add(fMobileOutput)
        .End();
    for (BGroupLayout* side : {transport, trailing}) {
        side->SetExplicitMinSize(BSize(topSideMin, B_SIZE_UNSET));
        side->SetExplicitMaxSize(BSize(topSideMax, B_SIZE_UNSET));
    }
    // the slider gives the button its room (its own minimum would push past the bar's edge)
    fMobileVolume->SetExplicitMinSize(BSize(topSideMin - output, B_SIZE_UNSET));

    fMobileBottom = new mk::MetalBar("mobile-bottom", mk::B_MOBILE_BOTTOM_BAR);
    fMobileBack = new mk::MetalButton("back", "Back", new BMessage(kMsgMobileBack), mk::B_BACK_BUTTON);
    fMobileSettings = new mk::MetalButton("settings", "Settings", new BMessage(kMsgShowSettings),
        mk::B_PILL_BUTTON);
    fMobileTabs = new mk::SegmentedControl("tabs", new BMessage(kMsgMobileTab));
    fMobileSearch = new mk::SearchField("search", "Search", new BMessage(kMsgMobileSearch));
    // Back or Settings on the left, as wide as the search field on the right: the tabs
    // stay centred. Both give way together on a narrow screen.
    BSize sideMin(ceilf(mk::TargetSize() * 2.6f), B_SIZE_UNSET);
    BSize sideMax(ceilf(mk::TargetSize() * 4.6f), B_SIZE_UNSET);
    fMobileSearch->SetExplicitMinSize(sideMin);
    fMobileSearch->SetExplicitMaxSize(sideMax);
    BGroupLayout* leading;
    BLayoutBuilder::Group<>(fMobileBottom->GroupLayout())
        .AddGroup(B_HORIZONTAL, 0)
            .GetLayout(&leading)
            .Add(fMobileBack)
            .Add(fMobileSettings)
            .AddGlue()
        .End()
        .AddGlue()
        .Add(fMobileTabs)
        .AddGlue()
        .Add(fMobileSearch);
    leading->SetExplicitMinSize(sideMin);
    leading->SetExplicitMaxSize(sideMax);
    fMobileBack->Hide();
    UpdateMobileTabs();

    // the library and the stage share the space between the bars; on a tablet they lie
    // between wooden rails
    fCover = new NowPlayingCover;
    BGroupView* stage = new BGroupView("library-stage", B_VERTICAL, 0);
    stage->GroupLayout()->AddView(fSplit);
    stage->GroupLayout()->AddView(fCover);
    fCover->Hide();
    fFrame = new mk::WoodFrame("library-frame", stage);
    fMobileTop->Hide();
    fMobileBottom->Hide();
    fRound = new RoundView();
    fRound->Hide();
    BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
        .Add(fRound)
        .Add(fMobileTop)
        .Add(fToolbar)
        .Add(fFrame)
        .Add(fStatus)
        .Add(fMobileBottom);
    BuildMenu();
    fToolbar->SetVolume(settings.volume);
    fToolbar->SetViewMode(fViewMode);
    fStatus->SetShuffle(settings.shuffle);
    fStatus->SetRepeat(settings.repeat);
    BScreen screen(this);
    if (!screen.Frame().Contains(frame.LeftTop()))
        MoveTo(40, 40);
    AddShortcut('F', B_COMMAND_KEY, new BMessage('fsrc'));
    ReloadSidebar();
    fSidebar->Select(fSource.c_str(), 0);
    ReloadContent();
    BMobileKit::PrepareWindow(this, [this](bool mobile) { SetMobile(mobile); });
    monitor_info info{};
    if (screen.GetMonitorInfo(&info) == B_OK && strncmp(info.name, "WS070Round", sizeof(info.name)) == 0)
        SetRound(true);
    // the speakers are ready in the list by the time it is first opened
    FindSpeakers();
}

void MainWindow::SetRound(bool enabled)
{
    if (fRoundShown == enabled || fMobile)
        return;
    fRoundShown = enabled;
    fRound->Reset();
    if (enabled) {
        fBeforeRound = Frame();
        fToolbar->Hide();
        fFrame->Hide();
        fStatus->Hide();
        fRound->Show();
        SetLook(B_NO_BORDER_WINDOW_LOOK);
        SetSizeLimits(0, B_SIZE_UNLIMITED, 0, B_SIZE_UNLIMITED);
        BRect screen = BScreen(this).Frame();
        MoveTo(screen.LeftTop());
        ResizeTo(screen.Width(), screen.Height());
        fRound->MakeFocus();
        UpdateNowPlaying();
    } else {
        fRound->Hide();
        fToolbar->Show();
        fFrame->Show();
        fStatus->Show();
        SetLook(B_TITLED_WINDOW_LOOK);
        MoveTo(fBeforeRound.LeftTop());
        ResizeTo(fBeforeRound.Width(), fBeforeRound.Height());
        fTrackList->MakeFocus(true);
    }
}

void MainWindow::ScreenChanged(BRect frame, color_space mode)
{
    BWindow::ScreenChanged(frame, mode);
    if (fRoundShown) {
        MoveTo(frame.LeftTop());
        ResizeTo(frame.Width(), frame.Height());
    }
}

bool MainWindow::PlayerPageShown() const
{
    return !fCover->IsHidden(fCover);
}

void MainWindow::ShowPlayerPage(bool show)
{
    if (show == PlayerPageShown())
        return;
    if (show) {
        fSplit->Hide();
        fCover->Show();
    } else {
        fCover->Hide();
        fSplit->Show();
    }
    // the cover's stage is black from edge to edge
    fFrame->SetRails(fMobile && !show);
}

void MainWindow::SetMobile(bool mobile)
{
    if (mobile == fMobile)
        return;
    if (mobile && fRoundShown)
        SetRound(false);
    fMobile = mobile;
    if (mobile) {
        fDesktopFrame = Frame();
        fToolbar->Hide();
        fStatus->Hide();
        fMobileTop->Show();
        fMobileBottom->Show();
        fMobileHome = fSource == "playlist" ? "playlists" : fSource;
        fMobileSearch->SetText(fSearch.c_str());
    } else {
        ShowPlayerPage(false);
        fMobileTop->Hide();
        fMobileBottom->Hide();
        fToolbar->Show();
        fStatus->Show();
        // the playlist tiles and an artist's songs are the touch library's own pages
        if (fSource == "playlists")
            fSource = "music";
        if (fSource == "artists")
            ClearDrillDown();
        fSidebar->Select(fSource.c_str(), fSource == "playlist" ? fPlaylistId : 0);
    }
    fFrame->SetRails(mobile);
    // The desktop card layout takes the largest minimum of all its pages,
    // including the offscreen MiniDisc tools. The touch library can shrink
    // to the space between navigation, transport and the system keyboard.
    BSize minimum = mobile ? BSize(0, 0) : BSize(B_SIZE_UNSET, B_SIZE_UNSET);
    fContent->SetExplicitMinSize(minimum);
    fSplit->SetExplicitMinSize(minimum);
    fSplit->SetItemCollapsed(0, mobile);
    // no splitter beside the collapsed sidebar
    static float splitter = fSplit->SplitterSize();
    fSplit->SetSplitterSize(mobile ? 0 : splitter);
    fTrackList->SetMobile(mobile);
    fArtists->TrackList()->SetMobile(mobile);
    fGrid->SetMobile(mobile);
    UpdateMobileTabs();
    ReloadContent();
    UpdateNowPlaying();
}

void MainWindow::UpdateMobileTabs()
{
    bool connected = App()->MiniDisc().State().connected;
    if (fMobileTabs->CountSegments() > 0 && connected == fMobileMiniDisc)
        return;
    // the MiniDisc has a tab while a recorder is connected
    fMobileMiniDisc = connected;
    fMobileTabs->RemoveSegments();
    for (int32 i = 0; i < kMobileTabCount; i++)
        if (strcmp(kMobileTabs[i].source, "minidisc") != 0 || connected)
            fMobileTabs->AddSegment(kMobileTabs[i].label);
    UpdateMobileChrome();
}

void MainWindow::UpdateMobileChrome()
{
    if (!fMobile)
        return;
    int32 tab = -1;
    const char* label = "Back";
    for (int32 i = 0; i < kMobileTabCount && i < fMobileTabs->CountSegments(); i++)
        if (fMobileHome == kMobileTabs[i].source) {
            tab = i;
            label = kMobileTabs[i].label;
        }
    fMobileTabs->Select(tab);
    // an album, an artist's songs or a playlist opened from a tab: Back returns to the tab
    bool drilled = fShownAlbum != 0 || !fDrillTracks.empty() || fSource == "playlist";
    fMobileBack->SetLabel(label);
    SetShown(fMobileBack, drilled);
    SetShown(fMobileSettings, !drilled);
}

void MainWindow::UpdateMobileArtwork()
{
    BBitmap* bitmap = nullptr;
    if (!fNowPlayingArt.key.empty())
        bitmap = App()->Art().Get(fNowPlayingArt.key, (int)(mk::TargetSize() * 2), &fNowPlayingArt);
    fMobileDisplay->SetArtwork(bitmap);
}

std::vector<AlbumCell> MainWindow::CellsFromArtists() const
{
    std::vector<AlbumCell> cells;
    Library& library = App()->GetLibrary();
    Library::Locker locker(library);
    for (int64_t id : library.AllArtistIds()) {
        const Artist* artist = library.ArtistById(id);
        if (!artist || (!fSearch.empty() && !ContainsNoCase(artist->name, fSearch)))
            continue;
        AlbumCell cell;
        cell.artistId = artist->id;
        cell.name = artist->name.empty() ? "Unknown Artist" : artist->name;
        cell.trackIds = artist->trackIds;
        size_t songs = artist->trackIds.size(), albums = artist->albumIds.size();
        BString caption;
        caption << (int)songs << (songs == 1 ? " Song, " : " Songs, ") << (int)albums
            << (albums == 1 ? " Album" : " Albums");
        cell.caption = caption.String();
        // the cover of one of their albums stands for the artist, as in the iPad's library
        for (int64_t albumId : artist->albumIds) {
            const Album* album = library.AlbumById(albumId);
            if (!album)
                continue;
            AlbumCell::Cover cover;
            cover.key = album->art;
            cover.artist = album->artist;
            cover.album = album->name;
            if (!album->trackIds.empty())
                if (const Track* first = library.TrackById(album->trackIds.front()))
                    cover.hint = first->uri;
            cell.mosaic.push_back(cover);
            break;
        }
        cells.push_back(std::move(cell));
    }
    return cells;
}

std::vector<AlbumCell> MainWindow::CellsFromPlaylists() const
{
    std::vector<AlbumCell> cells;
    Library& library = App()->GetLibrary();
    Library::Locker locker(library);
    for (int64_t id : library.AllPlaylistIds()) {
        const Playlist* playlist = library.PlaylistById(id);
        if (!playlist || (!fSearch.empty() && !ContainsNoCase(playlist->name, fSearch)))
            continue;
        AlbumCell cell;
        cell.playlistId = playlist->id;
        cell.name = playlist->name;
        cell.trackIds = playlist->trackIds;
        size_t songs = playlist->trackIds.size();
        cell.caption = (BString() << (int)songs << (songs == 1 ? " Song" : " Songs")).String();
        // the covers of its first four albums
        std::vector<std::string> seen;
        for (int64_t trackId : playlist->trackIds) {
            const Track* t = library.TrackById(trackId);
            if (!t)
                continue;
            AlbumCell::Cover cover;
            const Album* album = library.AlbumById(t->albumId);
            cover.artist = album ? album->artist : t->groupingArtist();
            cover.album = album ? album->name : t->album;
            cover.key = album ? album->art : t->art.empty() ? MakeAlbumArtKey(cover.artist, cover.album) : t->art;
            cover.hint = t->uri;
            if (std::find(seen.begin(), seen.end(), cover.key) != seen.end())
                continue;
            seen.push_back(cover.key);
            cell.mosaic.push_back(cover);
            if (cell.mosaic.size() == 4)
                break;
        }
        cells.push_back(std::move(cell));
    }
    return cells;
}

void MainWindow::ShowArtistSongs(int64_t artistId)
{
    // the artist's songs album by album, under a Back button to the artists
    ClearSearch();
    fSource = "artists";
    ClearDrillDown();
    {
        Library& library = App()->GetLibrary();
        Library::Locker locker(library);
        const Artist* artist = library.ArtistById(artistId);
        if (!artist)
            return;
        std::set<int64_t> theirs(artist->trackIds.begin(), artist->trackIds.end());
        for (int64_t albumId : artist->albumIds)
            if (const Album* album = library.AlbumById(albumId))
                for (int64_t id : album->trackIds)
                    if (theirs.erase(id))
                        fDrillTracks.push_back(id);
        for (int64_t id : artist->trackIds)
            if (theirs.count(id))
                fDrillTracks.push_back(id);
    }
    ReloadContent();
}

void MainWindow::OpenArtistPage(int64_t artistId)
{
    std::string name, album;
    {
        Library& library = App()->GetLibrary();
        Library::Locker locker(library);
        const Artist* artist = library.ArtistById(artistId);
        if (!artist)
            return;
        name = artist->name;
        // the album with the most songs tells apart artists who share the name
        size_t most = 0;
        for (int64_t albumId : artist->albumIds)
            if (const Album* found = library.AlbumById(albumId))
                if (found->trackIds.size() > most) {
                    most = found->trackIds.size();
                    album = found->name;
                }
    }
    if (name.empty())
        return;
    // one lookup at a time: a second click while MusicBrainz is asked does nothing
    static std::atomic<bool> busy{false};
    if (busy.exchange(true))
        return;
    bool known = !ArtistLinks::Shared().Known(name).empty();
    if (!known)
        fStatus->SetTransient(BString("Looking up ") << name.c_str() << " on MusicBrainz…", 4);
    std::thread([name, album] {
        std::string mbid = ArtistLinks::Shared().Resolve(name, album);
        std::string url = ArtistLinks::PageUrl(name, mbid);
        BUrl(url.c_str(), false).OpenWithPreferredApplication(true);
        busy = false;
    }).detach();
}

void MainWindow::LibraryScanProgress(const BString& text, bool done, int processed, int total)
{
    // the scan runs in the background: its page never pushes the playing song aside
    ToolbarView::Activity scan;
    scan.id = "scan";
    scan.kind = ToolbarView::kActivityScan;
    scan.detail = text;
    if (done) {
        scan.done = true;
        bool unchanged = text == "Library up to date";
        scan.headline = unchanged ? text : BString("Library updated");
        if (unchanged)
            scan.detail = total > 0 ? BString() << total << (total == 1 ? " song" : " songs") : BString();
        fToolbar->SetActivity(scan, false);
        ExpireActivity("scan", unchanged ? 2500000 : 6000000);
        return;
    }
    scan.headline = "Updating Library";
    if (total > 0) {
        scan.fraction = std::min(1.0f, (float)processed / total);
        scan.leftLabel << (int)(scan.fraction * 100) << "%";
        scan.detail = BString() << "Checked " << processed << " of " << total << " songs";
    }
    fToolbar->SetActivity(scan, false);
}

void MainWindow::ExpireActivity(const char* id, bigtime_t after)
{
    auto found = fActivityRunners.find(id);
    if (found != fActivityRunners.end())
        delete found->second;
    BMessage expired(kMsgActivityExpired);
    expired.AddString("id", id);
    fActivityRunners[id] = new BMessageRunner(BMessenger(this), &expired, after, 1);
}

void MainWindow::BuildMenu()
{
    // Amp keeps its chrome minimal like iTunes; the menu offers keyboard access to everything.
    BMenuBar* bar = new BMenuBar("menu");
    BMenu* file = new BMenu("File");
    file->AddItem(new BMenuItem("New Playlist…", new BMessage(kMsgNewPlaylist), 'N'));
    file->AddItem(new BMenuItem("Rescan Library", new BMessage(kMsgRescan), 'R'));
    file->AddSeparatorItem();
    file->AddItem(new BMenuItem("Settings…", new BMessage(kMsgShowSettings), ','));
    file->AddSeparatorItem();
    file->AddItem(new BMenuItem("About Amp", new BMessage(kMsgAbout)));
    file->AddItem(new BMenuItem("Quit", new BMessage(B_QUIT_REQUESTED), 'Q'));
    bar->AddItem(file);
    BMenu* controls = new BMenu("Controls");
    controls->AddItem(new BMenuItem("Play/Pause", new BMessage(kMsgPlayPause), 'P'));
    controls->AddItem(new BMenuItem("Stop", new BMessage(kMsgStop), '.'));
    controls->AddItem(new BMenuItem("Next", new BMessage(kMsgNext), B_RIGHT_ARROW));
    controls->AddItem(new BMenuItem("Previous", new BMessage(kMsgPrevious), B_LEFT_ARROW));
    controls->AddSeparatorItem();
    controls->AddItem(new BMenuItem("Shuffle", new BMessage(kMsgToggleShuffle), 'S'));
    controls->AddItem(new BMenuItem("Repeat", new BMessage(kMsgToggleRepeat), 'T'));
    bar->AddItem(controls);
    BMenu* view = new BMenu("View");
    BMessage* list = new BMessage(kMsgViewMode);
    list->AddInt32("mode", 0);
    view->AddItem(new BMenuItem("as List", list, '1'));
    BMessage* grouped = new BMessage(kMsgViewMode);
    grouped->AddInt32("mode", 1);
    view->AddItem(new BMenuItem("as Album List", grouped, '2'));
    BMessage* grid = new BMessage(kMsgViewMode);
    grid->AddInt32("mode", 2);
    view->AddItem(new BMenuItem("as Grid", grid, '3'));
    view->AddItem(new BMenuItem("Round Player", new BMessage(kMsgRound), 'D'));
    bar->AddItem(view);
    // The menu bar is hidden behind the toolbar in the iTunes look; keep it for shortcuts only.
    bar->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, 0));
    bar->Hide();
    AddChild(bar);
    SetKeyMenuBar(bar);
}

bool MainWindow::QuitRequested()
{
    if (App()->MiniDisc().Busy()) {
        BAlert* alert = new BAlert("Quit Amp",
            "Amp is writing to the MiniDisc.\n\nIf you quit now, the song being written is lost and the recorder "
            "may have to be reconnected.",
            "Keep Writing", "Quit", nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
        alert->SetShortcut(0, B_ESCAPE);
        if (alert->Go() != 1)
            return false;
    }
    delete fMDClearRunner;
    fMDClearRunner = nullptr;
    for (auto& runner : fActivityRunners)
        delete runner.second;
    fActivityRunners.clear();
    SaveGeometry();
    be_app->PostMessage(B_QUIT_REQUESTED);
    return true;
}

void MainWindow::SaveGeometry()
{
    BRect frame = fMobile ? fDesktopFrame : fRoundShown ? fBeforeRound : Frame();
    App()->GetSettings().Modify([&](SettingsData& d) {
        d.windowX = (int)frame.left;
        d.windowY = (int)frame.top;
        d.windowW = (int)frame.Width();
        d.windowH = (int)frame.Height();
        d.viewMode = fViewMode;
        d.playlistViewMode = fPlaylistViewMode;
        d.selectedSource = fSource == "playlist" || fSource == "playlists" || fSource == "minidisc" ? "music" : fSource;
        // the split item is the scroll view (list plus scroll bar), not the list alone
        BView* sidebarItem = fSidebar->Parent() ? fSidebar->Parent() : fSidebar;
        if (!fMobile && !fRoundShown) d.sidebarWidth = (int)sidebarItem->Frame().Width();
        d.volume = App()->GetPlayer().Volume();
        d.shuffle = App()->GetPlayer().Shuffle();
        d.repeat = (int)App()->GetPlayer().Repeat();
    });
}

void MainWindow::ReloadSidebar()
{
    std::vector<SidebarPlaylist> lists;
    Library& library = App()->GetLibrary();
    bool playlistGone = fSource == "playlist";
    {
        Library::Locker locker(library);
        for (int64_t id : library.AllPlaylistIds()) {
            const Playlist* p = library.PlaylistById(id);
            if (!p)
                continue;
            lists.push_back({p->id, p->name.c_str()});
            if (p->id == fPlaylistId)
                playlistGone = false;
        }
    }
    fSidebar->SetPlaylists(lists);
    // the playlist on show went away
    if (playlistGone) {
        fSource = "music";
        fPlaylistId = 0;
        ClearDrillDown();
        fSidebar->Select("music", 0);
    }
}

std::vector<int64_t> MainWindow::FilterTracks(const std::vector<int64_t>& ids) const
{
    if (fSearch.empty())
        return ids;
    Library& library = App()->GetLibrary();
    Library::Locker locker(library);
    std::vector<int64_t> result;
    for (int64_t id : ids) {
        const Track* t = library.TrackById(id);
        if (!t)
            continue;
        if (ContainsNoCase(t->title, fSearch) || ContainsNoCase(t->artist, fSearch) || ContainsNoCase(t->album, fSearch)
            || ContainsNoCase(t->albumArtist, fSearch))
            result.push_back(id);
    }
    return result;
}

std::vector<AlbumCell> MainWindow::CellsFromLibrary() const
{
    std::vector<AlbumCell> cells;
    Library& library = App()->GetLibrary();
    Library::Locker locker(library);
    for (int64_t id : library.AllAlbumIds()) {
        const Album* a = library.AlbumById(id);
        if (!a)
            continue;
        if (!fSearch.empty() && !ContainsNoCase(a->name, fSearch) && !ContainsNoCase(a->artist, fSearch))
            continue;
        AlbumCell cell;
        cell.albumId = a->id;
        cell.name = a->name;
        cell.artist = a->artist;
        cell.artKey = a->art;
        cell.year = a->year;
        cell.trackIds = a->trackIds;
        if (!a->trackIds.empty())
            if (const Track* first = library.TrackById(a->trackIds.front()))
                cell.localHint = first->uri;
        cells.push_back(std::move(cell));
    }
    return cells;
}

std::vector<AlbumCell> MainWindow::CellsFromTracks(const std::vector<int64_t>& tracks) const
{
    // one cell per album, in order of first appearance; a cell holds only the songs that are
    // in the given list (a playlist usually has a few songs of an album, not all of it)
    std::vector<AlbumCell> cells;
    std::map<std::string, size_t> byKey;
    Library& library = App()->GetLibrary();
    Library::Locker locker(library);
    for (int64_t id : tracks) {
        const Track* t = library.TrackById(id);
        if (!t)
            continue;
        std::string artist = t->groupingArtist().empty() ? "Unknown Artist" : t->groupingArtist();
        std::string name = t->album.empty() ? "Unknown Album" : t->album;
        std::string key = t->albumId != 0 ? "#" + std::to_string(t->albumId)
            : ToLower(artist) + "|" + ToLower(name);
        auto found = byKey.find(key);
        if (found == byKey.end()) {
            AlbumCell cell;
            const Album* album = library.AlbumById(t->albumId);
            if (album) {
                cell.name = album->name;
                cell.artist = album->artist;
                cell.artKey = album->art;
                cell.year = album->year;
            } else {
                cell.name = name;
                cell.artist = artist;
                cell.artKey = t->art.empty() ? MakeAlbumArtKey(artist, name) : t->art;
                cell.year = t->year;
            }
            cell.localHint = t->uri;
            found = byKey.emplace(key, cells.size()).first;
            cells.push_back(std::move(cell));
        }
        cells[found->second].trackIds.push_back(id);
    }
    return cells;
}

void MainWindow::ClearDrillDown()
{
    // called whenever a different list is about to be shown: it starts without a selection
    fShownAlbum = 0;
    fShownAlbumArtist.clear();
    fShownAlbumName.clear();
    fDrillTracks.clear();
    fTrackList->ClearSelection();
}

void MainWindow::ReloadContent()
{
    Library& library = App()->GetLibrary();
    fLastReload = system_time();
    if (fRoundShown && fPlayerState == kStopped)
        fRound->Invalidate();
    fLibraryDirty = false;
    fToolbar->SetViewMode(CurrentViewMode());
    fToolbar->SetViewButtonsShown(ViewModeApplies());
    UpdateMobileChrome();
    if (fMobile && fSource == "playlists") {
        fGrid->SetEmptyText(fSearch.empty() ? "No Playlists" : "No Matching Playlists");
        fGrid->SetCells(CellsFromPlaylists());
        fCards->SetVisibleItem((int32)1);
        return;
    }
    if (fMobile && fSource == "artists") {
        if (fDrillTracks.empty()) {
            fGrid->SetEmptyText(fSearch.empty() ? "No Artists" : "No Matching Artists");
            fGrid->SetCells(CellsFromArtists());
            fCards->SetVisibleItem((int32)1);
            return;
        }
        // an artist's songs: shown below like any other drill-down
    }
    if (fSource == "minidisc") {
        fCards->SetVisibleItem((int32)3);
        MiniDiscChanged();
        return;
    }
    if (fSource == "artists" && !fMobile) {
        std::vector<int64_t> artists;
        {
            Library::Locker locker(library);
            for (int64_t id : library.AllArtistIds()) {
                const Artist* a = library.ArtistById(id);
                if (a && (fSearch.empty() || ContainsNoCase(a->name, fSearch)))
                    artists.push_back(id);
            }
        }
        fArtists->SetArtists(artists);
        fArtists->TrackList()->SetNowPlaying(fNowPlayingTrack, fPlayerState);
        fCards->SetVisibleItem((int32)2);
        UpdateSummary(fArtists->TrackList()->Tracks());
        return;
    }

    // 1. the songs of the current source
    std::vector<int64_t> tracks;
    int64_t editablePlaylist = 0;
    bool drillDown = fShownAlbum != 0 || !fDrillTracks.empty();
    {
        Library::Locker locker(library);
        if (fShownAlbum != 0) {
            if (const Album* album = library.AlbumById(ResolveShownAlbum(library)))
                tracks = album->trackIds;
        } else if (!fDrillTracks.empty()) {
            tracks = fDrillTracks;
        } else if (fSource == "playlist") {
            if (const Playlist* p = library.PlaylistById(fPlaylistId)) {
                tracks = p->trackIds;
                editablePlaylist = p->id;
                fTrackList->SetEmptyText("Drag songs here or use \"Add to Playlist\" to fill this playlist");
            }
        } else {
            tracks = library.AllTrackIds();
            fTrackList->SetEmptyText("No songs yet. Add library folders in Settings (File > Settings…).");
        }
    }
    // 2. search filter; an editable playlist keeps the playlist position of every shown row
    std::vector<int32> positions;
    if (!fSearch.empty() && !drillDown) {
        std::vector<int64_t> filtered;
        Library::Locker locker(library);
        for (size_t i = 0; i < tracks.size(); i++) {
            const Track* t = library.TrackById(tracks[i]);
            if (!t)
                continue;
            if (ContainsNoCase(t->title, fSearch) || ContainsNoCase(t->artist, fSearch) || ContainsNoCase(t->album, fSearch)
                || ContainsNoCase(t->albumArtist, fSearch)) {
                filtered.push_back(tracks[i]);
                positions.push_back((int32)i);
            }
        }
        tracks.swap(filtered);
    }
    if (editablePlaylist == 0 || drillDown)
        positions.clear();

    // 3. the view: covers, album list or plain list
    int viewMode = CurrentViewMode();
    bool grid = !drillDown && (fSource == "albums" || viewMode == 2);
    if (grid) {
        fGrid->SetEmptyText(fSearch.empty() ? "No Albums" : "No Matching Albums");
        if (fSource == "playlist")
            fGrid->SetCells(CellsFromTracks(tracks));
        else
            fGrid->SetCells(CellsFromLibrary());
        fCards->SetVisibleItem((int32)1);
        if (fSource == "albums") {
            Library::Locker locker(library);
            tracks = library.AllTrackIds();
        }
        UpdateSummary(tracks);
        return;
    }
    int mode = (drillDown || viewMode != 0) ? TrackListView::kGrouped : TrackListView::kPlain;
    fTrackList->SetTracks(tracks, mode, drillDown ? 0 : editablePlaylist, positions);
    fTrackList->SetNowPlaying(fNowPlayingTrack, fPlayerState);
    fCards->SetVisibleItem((int32)0);
    UpdateSummary(tracks);
}

void MainWindow::UpdateSummary(const std::vector<int64_t>& tracks)
{
    UpdateMiniDiscButton();
    Library& library = App()->GetLibrary();
    size_t count = 0;
    int64_t duration = 0;
    int64_t bytes = 0;
    {
        Library::Locker locker(library);
        for (int64_t id : tracks) {
            const Track* t = library.TrackById(id);
            if (!t)
                continue;
            count++;
            duration += t->durationMs;
            bytes += t->sizeBytes;
        }
    }
    BString text;
    text << (int)count << (count == 1 ? " song" : " songs");
    double hours = duration / 3600000.0;
    if (hours >= 1)
        text << ", " << BString().SetToFormat("%.1f hours", hours);
    else if (duration > 0)
        text << ", " << BString().SetToFormat("%.1f minutes", duration / 60000.0);
    if (bytes > 0)
        text << ", " << (bytes > 1024 * 1024 * 1024 ? BString().SetToFormat("%.2f GB", bytes / 1073741824.0)
            : BString().SetToFormat("%.1f MB", bytes / 1048576.0));
    fStatus->SetSummary(text);
}

void MainWindow::ClearSearch()
{
    // a search belongs to the list it was typed in: carried into a playlist it would hide
    // songs there with no sign of why (songs dropped in "vanish", the count looks wrong)
    if (fSearch.empty())
        return;
    fSearch.clear(); // first, so the field's modification message finds nothing changed
    fToolbar->SearchField()->SetText("");
    fMobileSearch->SetText("");
}

void MainWindow::SelectSource(const std::string& source, int64_t playlistId, bool play)
{
    if (source != fSource || playlistId != fPlaylistId)
        ClearSearch();
    fSource = source;
    fPlaylistId = playlistId;
    if (fMobile) {
        // the tab stays on Playlists while one of them is open
        fMobileHome = source == "playlist" ? "playlists" : source;
        ShowPlayerPage(false);
    }
    ClearDrillDown();
    fSidebar->Select(source.c_str(), playlistId);
    if (source == "minidisc")
        App()->MiniDisc().Refresh(true);
    ReloadContent();
    if (play) {
        std::vector<int64_t> tracks = fTrackList->Tracks();
        if (!tracks.empty())
            App()->GetPlayer().PlayTracks(tracks, 0);
    }
}

void MainWindow::ShowAlbum(int64_t albumId)
{
    ClearDrillDown();
    fShownAlbum = albumId;
    {
        Library& library = App()->GetLibrary();
        Library::Locker locker(library);
        const Album* album = library.AlbumById(albumId);
        fShownAlbumArtist = album ? album->artist : std::string();
        fShownAlbumName = album ? album->name : std::string();
    }
    if (fSource == "artists" || fSource == "playlist" || fSource == "minidisc")
        fSource = "music";
    fSidebar->Select(fSource.c_str(), 0);
    ReloadContent();
}

void MainWindow::ShowNowPlaying()
{
    int64_t trackId = fNowPlayingTrack;
    if (trackId == 0)
        return;
    std::vector<int64_t> queue = App()->GetPlayer().QueueTracks();
    int64_t albumId = 0;
    std::vector<int64_t> songs;
    {
        Library& library = App()->GetLibrary();
        Library::Locker locker(library);
        const Track* playing = library.TrackById(trackId);
        if (!playing)
            return;
        if (library.AlbumById(playing->albumId))
            albumId = playing->albumId;
        else {
            // a song the index has no album for yet (a scan is running): the songs of its
            // album that are in the play queue stand in for it
            std::string artist = ToLower(playing->groupingArtist()), name = ToLower(playing->album);
            for (int64_t id : queue)
                if (const Track* t = library.TrackById(id))
                    if (t->albumId == 0 && ToLower(t->groupingArtist()) == artist && ToLower(t->album) == name)
                        songs.push_back(id);
            if (std::find(songs.begin(), songs.end(), trackId) == songs.end())
                songs = {trackId};
        }
    }
    if (albumId != 0)
        ShowAlbum(albumId);
    else {
        ClearDrillDown();
        fDrillTracks = songs;
        if (fSource == "artists" || fSource == "playlist" || fSource == "minidisc")
            fSource = "music";
        fSidebar->Select(fSource.c_str(), 0);
        ReloadContent();
    }
    // the list may have just become visible: it scrolls to the song after the window's layout
    BMessage select(kMsgSelectNowPlaying);
    select.AddInt64("track", trackId);
    PostMessage(&select);
}

int64_t MainWindow::ResolveShownAlbum(Library& library)
{
    // The index numbers albums afresh whenever it is rebuilt, which a running scan does
    // every few seconds: the id opened from the grid soon names another album (#9). The
    // album is found again by artist and name; while it is not there (its songs are still
    // being read) the list stays empty rather than showing a stranger.
    if (fShownAlbum == 0 || fShownAlbumName.empty())
        return fShownAlbum;
    const Album* album = library.AlbumById(fShownAlbum);
    if (album && album->artist == fShownAlbumArtist && album->name == fShownAlbumName)
        return fShownAlbum;
    int64_t found = library.AlbumIdFor(fShownAlbumArtist, fShownAlbumName);
    if (found != 0)
        fShownAlbum = found;
    return found;
}

void MainWindow::ShowArtist(int64_t artistId)
{
    if (fMobile) {
        ShowArtistSongs(artistId);
        return;
    }
    ClearSearch(); // the artist may not match the search, and the filtered list would lack it
    fSource = "artists";
    ClearDrillDown();
    fSidebar->Select("artists", 0);
    ReloadContent();
    fArtists->SelectArtist(artistId);
    UpdateSummary(fArtists->TrackList()->Tracks());
}

void MainWindow::SetViewMode(int mode)
{
    if (!ViewModeApplies())
        return; // the menu's shortcuts while the buttons are hidden
    // playlists remember their own view, separate from the library's
    if (fSource == "playlist")
        fPlaylistViewMode = mode;
    else
        fViewMode = mode;
    ClearDrillDown();
    ReloadContent();
}

void MainWindow::UpdateNowPlaying()
{
    Player& player = App()->GetPlayer();
    fPlayerState = player.State();
    fNowPlayingTrack = player.CurrentTrack();
    fToolbar->SetPlayerState(fPlayerState);
    BString title, artist, album;
    ArtRequest art;
    if (fNowPlayingTrack) {
        Library& library = App()->GetLibrary();
        Library::Locker locker(library);
        if (const Track* t = library.TrackById(fNowPlayingTrack)) {
            title = t->title.c_str();
            artist = t->artist.c_str();
            album = t->album.c_str();
            // the album's cover when the track belongs to a library album, else the track's own
            const Album* owner = library.AlbumById(t->albumId);
            ArtKey key = owner ? owner->art : t->art;
            std::string albumArtist = owner ? owner->artist : t->groupingArtist();
            if (key.empty())
                key = MakeAlbumArtKey(albumArtist, t->album);
            art = App()->Art().RequestFor(key, albumArtist, t->album, t->uri, false);
        }
    }
    fMobileTransport->SetSegmentGlyph(1, fPlayerState == kPlaying ? mk::B_GLYPH_PAUSE : mk::B_GLYPH_PLAY);
    if (fPlayerState == kStopped)
        fMobileDisplay->SetText("", "", "");
    else
        fMobileDisplay->SetText(title.String(), artist.String(), album.String());
    fNowPlayingArt = fPlayerState == kStopped ? ArtRequest() : art;
    if (fRoundShown) {
        fRound->SetTrack(title, artist, album, fNowPlayingArt, fPlayerState);
        fRound->SetProgress(fPlayerState == kStopped ? 0 : player.PositionMs(),
            fPlayerState == kStopped ? 0 : player.DurationMs());
    }
    UpdateMobileArtwork();
    if (fPlayerState == kStopped)
        fCover->SetTrack(fNowPlayingArt, "", "", "");
    else
        fCover->SetTrack(fNowPlayingArt, title, artist, album);
    fToolbar->SetTrackInfo(title, artist, album);
    fToolbar->SetArtwork(art);
    fToolbar->SetQuality(QualityFor(fNowPlayingTrack));
    fTrackList->SetNowPlaying(fNowPlayingTrack, fPlayerState);
    fArtists->TrackList()->SetNowPlaying(fNowPlayingTrack, fPlayerState);
    if (fPlayerState == kStopped)
        SetTitle("Amp");
    else {
        BString windowTitle(title);
        if (!artist.IsEmpty())
            windowTitle << " — " << artist;
        windowTitle << " — Amp";
        SetTitle(windowTitle.String());
    }
}

// #pragma mark - Speakers

void MainWindow::FindSpeakers()
{
    if (fSearchesRunning > 0)
        return;
    fSearchesRunning = RemoteOutput::kSourceCount;
    RemoteOutput::StartDiscovery(BMessenger(this));
}

std::vector<RemoteDevice> MainWindow::Speakers() const
{
    auto devices = fFound[RemoteOutput::kSourceNetwork];
    const auto& amps = fFound[RemoteOutput::kSourceAmp];
    devices.insert(devices.end(), amps.begin(), amps.end());
    return speakers::Merge(fFound[RemoteOutput::kSourceSonos], devices);
}

OutputChoices MainWindow::Choices() const
{
    OutputChoices choices;
    choices.devices = Speakers();
    // "searching" only matters while there is nothing to show yet
    choices.searching = fSearchesRunning > 0;
    if (fSearched[0] && fSearched[1] && !fSearchError[0].IsEmpty() && !fSearchError[1].IsEmpty())
        choices.error = fSearchError[0];
    choices.state = fOutputState;
    choices.uuid = fOutputUuid;
    // the speaker playing stays in the list while a new search has not found it (yet)
    if (!fOutputUuid.IsEmpty()) {
        bool listed = false;
        for (const RemoteDevice& device : choices.devices)
            listed = listed || fOutputUuid == device.uuid.c_str();
        if (!listed) {
            RemoteDevice playing;
            playing.uuid = fOutputUuid.String();
            playing.name = App()->GetPlayer().OutputName();
            playing.kind = (RemoteDevice::Kind)fOutputKind;
            choices.devices.push_back(playing);
        }
    }
    return choices;
}

void MainWindow::UpdateOutputPicker()
{
    if (!fOutputPicker.IsValid())
        return;
    BMessage update;
    OutputPicker::Archive(Choices(), update);
    fOutputPicker.SendMessage(&update);
}

void MainWindow::ShowOutputs(BRect where)
{
    if (fOutputPicker.IsValid()) {
        // a second click on the button closes the list
        fOutputPicker.SendMessage(B_QUIT_REQUESTED);
        return;
    }
    // the click that took the list away (it closes when another window is clicked)
    if (system_time() - fOutputPickerClosedAt < 300000)
        return;
    // the speakers found last show at once; a fresh search adds the new ones and takes away
    // the ones that are gone while the list is open
    FindSpeakers();
    OutputPicker* picker = new OutputPicker(BMessenger(this), where, fMobile, Choices());
    fOutputPicker = BMessenger(picker);
    picker->Show();
}

void MainWindow::ChooseOutput(const BString& uuid)
{
    Player& player = App()->GetPlayer();
    // this computer, or the speaker in use (or connecting) chosen again: play here
    if (uuid.IsEmpty() || uuid == player.OutputUuid().c_str()) {
        player.DisconnectRemote();
        return;
    }
    for (const RemoteDevice& device : Speakers())
        if (uuid == device.uuid.c_str()) {
            player.ConnectRemote(device);
            return;
        }
}

void MainWindow::OutputChanged(BMessage* message)
{
    OutputState previous = fOutputState;
    fOutputState = (OutputState)message->GetInt32("state", kOutputLocal);
    fOutputUuid = message->GetString("uuid", "");
    fOutputKind = message->GetInt32("kind", RemoteDevice::kSonos);
    BString name = message->GetString("name", "");
    BString error = message->GetString("error", "");
    float volume = message->GetFloat("volume", 0.8f);
    fToolbar->SetOutput(fOutputState);
    fMobileOutput->SetOutput(fOutputState);
    // the slider shows the volume of where the sound goes
    fToolbar->SetVolume(volume);
    if (!fMobileVolume->IsTracking())
        fMobileVolume->SetValue((int32)(volume * 1000));
    UpdateOutputPicker();

    // the display tells of the connection
    ToolbarView::Activity activity;
    activity.id = "sonos";
    activity.kind = ToolbarView::kActivitySonos;
    activity.detail = speakers::ProtocolName((RemoteDevice::Kind)fOutputKind).c_str();
    switch (fOutputState) {
        case kOutputConnecting:
            activity.headline << "Connecting to " << name << "…";
            activity.cancelCommand = kMsgCancelOutput;
            fToolbar->SetActivity(activity);
            break;
        case kOutputRemote:
            if (previous == kOutputRemote)
                break; // the room's volume changed
            activity.headline << "Playing on " << name;
            activity.fraction = 1;
            activity.done = true;
            fToolbar->SetActivity(activity);
            ExpireActivity("sonos", 4000000);
            break;
        case kOutputLocal:
            if (error.IsEmpty()) {
                fToolbar->RemoveActivity("sonos");
                break;
            }
            activity.headline << (previous == kOutputConnecting ? "Cannot connect to " : "Lost the connection to ")
                << name;
            activity.detail = error;
            activity.fraction = 1;
            activity.done = true;
            activity.failed = true;
            fToolbar->SetActivity(activity);
            ExpireActivity("sonos", 8000000);
            if (fMobile) {
                // the touch layout has no display pages: say it out loud
                BString detail(error);
                detail.Capitalize();
                BString text(activity.headline);
                text << ".\n\n" << detail << ".";
                (new BAlert(speakers::ProtocolName((RemoteDevice::Kind)fOutputKind).c_str(), text.String(), "OK", nullptr, nullptr, B_WIDTH_AS_USUAL,
                    B_WARNING_ALERT))->Go(nullptr);
            }
            break;
    }
}

BString MainWindow::QualityFor(int64_t trackId)
{
    Library& library = App()->GetLibrary();
    Library::Locker locker(library);
    const Track* track = library.TrackById(trackId);
    return track ? QualityLabel(track->lossless, track->bitrate).c_str() : "";
}

// Playback changes run on the same looper as local presses. Recheck play/pause
// here so two clients asking for the same state never toggle each other back.
void MainWindow::SharedControl(BMessage* message)
{
    Player& player = App()->GetPlayer();
    const char* expected = message->GetString("stream", "");
    if (!App()->Remote().Running() || (*expected && player.Snapshot().stream != expected))
        return; // The receiver changed songs while this message was pending.
    int64 value = message->GetInt64("value", 0);
    switch (message->GetInt32("action", -1)) {
        case Sharing::Play:
            if (player.State() != kPlaying)
                player.PlayPause();
            if (player.State() == kStopped && player.QueueTracks().empty())
                player.PlayTracks(App()->GetLibrary().AllTrackIds(), 0);
            break;
        case Sharing::Pause:
            if (player.State() == kPlaying)
                player.PlayPause();
            break;
        case Sharing::Previous: player.Previous(); break;
        case Sharing::Next: player.Next(); break;
        case Sharing::StopPlayback: player.Stop(); break;
        case Sharing::Seek: player.Seek(std::min<int64>(value, player.DurationMs())); break;
        case Sharing::Volume: {
            float volume = value / 100.f;
            player.SetVolume(volume);
            fToolbar->SetVolume(volume);
            fMobileVolume->SetValue(value * 10);
            break;
        }
        case Sharing::PlayTrack: {
            auto ids = App()->GetLibrary().AllTrackIds();
            auto chosen = std::find(ids.begin(), ids.end(), value);
            if (chosen != ids.end())
                player.PlayTracks(ids, chosen - ids.begin());
            break;
        }
        case Sharing::QueueTrack: player.EnqueueNext({value}); break;
    }
}

void MainWindow::MessageReceived(BMessage* message)
{
    Player& player = App()->GetPlayer();
    Library& library = App()->GetLibrary();
    switch (message->what) {
        case kMsgRound:
            SetRound(!fRoundShown);
            break;
        case kMsgSharedControl:
            SharedControl(message);
            break;
        case kMsgMobileCover:
            ShowPlayerPage(!PlayerPageShown());
            break;
        case kMsgMobileSeek:
            player.Seek((int64_t)(message->GetFloat("fraction", 0) * (double)player.DurationMs()));
            break;
        case kMsgMobileVolume: {
            float volume = fMobileVolume->Value() / 1000.0f;
            player.SetVolume(volume);
            fToolbar->SetVolume(volume);
            break;
        }
        // ---- Speakers
        case kMsgShowOutputs:
            ShowOutputs(message->GetRect("where", BRect()));
            break;
        case kMsgOutputPickerClosed:
            fOutputPicker = BMessenger();
            fOutputPickerClosedAt = system_time();
            break;
        case kMsgSpeakersFound: {
            int32 source = message->GetInt32("source", RemoteOutput::kSourceSonos);
            if (source < 0 || source >= RemoteOutput::kSourceCount)
                break;
            fFound[source] = RemoteOutput::Devices(*message);
            fSearchError[source] = message->GetString("error", "");
            fSearched[source] = true;
            if (fSearchesRunning > 0)
                fSearchesRunning--;
            UpdateOutputPicker();
            break;
        }
        case kMsgChooseOutput:
            ChooseOutput(message->GetString("uuid", ""));
            break;
        case kMsgCancelOutput:
            player.DisconnectRemote();
            break;
        case kMsgOutputChanged:
            OutputChanged(message);
            break;
        case kMsgMobileTab: {
            int32 index = message->GetInt32("index", -1);
            if (index < 0 || index >= kMobileTabCount)
                break;
            // a tab chosen again goes back to its first page
            SelectSource(kMobileTabs[index].source, 0);
            break;
        }
        case kMsgMobileBack:
            SelectSource(fMobileHome, 0);
            break;
        case kMsgMobileSearch: {
            std::string text = fMobileSearch->Text();
            if (text != fSearch) {
                fSearch = text;
                fToolbar->SearchField()->SetText(text.c_str());
                ClearDrillDown();
                ReloadContent();
            }
            break;
        }
        case BMobileKit::B_MOBILE_VIEW_CHANGED:
            SetMobile(message->GetBool("mobile", false));
            break;
        case B_COLORS_UPDATED:
            // the system switched between light and dark: every view paints from the palette
            // that goes with the new colours
            theme::InvalidateAll(this);
            fFrame->ColorsChanged();
            BWindow::MessageReceived(message);
            break;
        case kMsgPlayPause:
            player.PlayPause();
            if (player.State() == kStopped && player.QueueTracks().empty()) {
                if (fRoundShown) {
                    player.PlayTracks(library.AllTrackIds(), 0);
                    break;
                }
                // nothing queued: play the current view from the selection
                TrackListView* list = fSource == "artists" ? fArtists->TrackList() : fTrackList;
                std::vector<int64_t> tracks = list->Tracks();
                if (!tracks.empty()) {
                    std::vector<int64_t> selected = list->SelectedTracks();
                    int index = 0;
                    if (!selected.empty())
                        for (size_t i = 0; i < tracks.size(); i++)
                            if (tracks[i] == selected.front())
                                index = (int)i;
                    player.PlayTracks(tracks, index);
                }
            }
            break;
        case kMsgStop:
            player.Stop();
            break;
        case kMsgNext:
            player.Next();
            break;
        case kMsgPrevious:
            player.Previous();
            break;
        case kMsgSeek: {
            int64 position = 0;
            if (message->FindInt64("position", &position) == B_OK)
                player.Seek(position);
            break;
        }
        case kMsgVolumeChanged: {
            float volume = 0.8f;
            if (message->FindFloat("volume", &volume) == B_OK) {
                player.SetVolume(volume);
                if (!fMobileVolume->IsTracking())
                    fMobileVolume->SetValue((int32)(volume * 1000));
            }
            break;
        }
        case kMsgToggleShuffle:
            player.SetShuffle(!player.Shuffle());
            fStatus->SetShuffle(player.Shuffle());
            fMobileDisplay->SetShuffle(player.Shuffle());
            break;
        case kMsgToggleRepeat: {
            int next = ((int)player.Repeat() + 1) % 3;
            player.SetRepeat((RepeatMode)next);
            fStatus->SetRepeat(next);
            fMobileDisplay->SetRepeat(next);
            break;
        }
        case kMsgViewMode: {
            int32 mode = 0;
            if (message->FindInt32("mode", &mode) == B_OK)
                SetViewMode(mode);
            break;
        }
        case 'fsrc':
            fToolbar->SearchField()->MakeFocus(true);
            break;
        case kMsgSearch: {
            std::string text = fToolbar->SearchField()->Text();
            if (text != fSearch) {
                fSearch = text;
                fMobileSearch->SetText(text.c_str());
                ClearDrillDown();
                ReloadContent();
            }
            break;
        }
        case kMsgSourceSelected: {
            const char* source = nullptr;
            int64 playlistId = 0;
            bool play = false;
            message->FindString("source", &source);
            message->FindInt64("playlist", &playlistId);
            message->FindBool("play", &play);
            if (source)
                SelectSource(source, playlistId, play);
            break;
        }
        case kMsgPlayTracks: {
            std::vector<int64_t> tracks;
            int64 id;
            for (int32 i = 0; message->FindInt64("tracks", i, &id) == B_OK; i++)
                tracks.push_back(id);
            if (tracks.empty())
                break;
            bool next = false, append = false;
            message->FindBool("next", &next);
            message->FindBool("append", &append);
            if (next)
                player.EnqueueNext(tracks);
            else if (append)
                player.EnqueueLast(tracks);
            else {
                int32 index = 0;
                message->FindInt32("index", &index);
                player.PlayTracks(tracks, index);
            }
            break;
        }
        case kMsgShowAlbum: {
            int64 albumId = 0;
            if (message->FindInt64("album", &albumId) == B_OK && albumId)
                ShowAlbum(albumId);
            break;
        }
        case kMsgShowNowPlaying:
            ShowNowPlaying();
            break;
        case kMsgSelectNowPlaying:
            fTrackList->SelectTrack(message->GetInt64("track", 0), true);
            break;
        case kMsgShowTracks: {
            // the songs of one album inside the current playlist, opened from the cover grid
            ClearDrillDown();
            int64 id;
            for (int32 i = 0; message->FindInt64("tracks", i, &id) == B_OK; i++)
                fDrillTracks.push_back(id);
            ReloadContent();
            break;
        }
        case kMsgShowArtist: {
            int64 artistId = 0;
            if (message->FindInt64("artist", &artistId) == B_OK && artistId)
                ShowArtist(artistId);
            break;
        }
        case kMsgOpenArtistPage:
            OpenArtistPage(message->GetInt64("artist", 0));
            break;
        case kMsgNewPlaylist: {
            BMessage* templ = new BMessage(kMsgNewPlaylistNamed);
            int64 id;
            for (int32 i = 0; message->FindInt64("tracks", i, &id) == B_OK; i++)
                templ->AddInt64("tracks", id);
            NameDialog* dialog = new NameDialog(this, "New Playlist", "Name:", "Untitled Playlist", templ, BMessenger(this));
            dialog->Show();
            break;
        }
        case kMsgNewPlaylistNamed: {
            const char* name = nullptr;
            if (message->FindString("name", &name) != B_OK)
                break;
            int64_t playlistId = library.CreatePlaylist(name);
            std::vector<int64_t> tracks;
            int64 id;
            for (int32 i = 0; message->FindInt64("tracks", i, &id) == B_OK; i++)
                tracks.push_back(id);
            if (!tracks.empty())
                library.AddToPlaylist(playlistId, tracks);
            ReloadSidebar();
            SelectSource("playlist", playlistId);
            break;
        }
        case kMsgRenamePlaylist: {
            int64 playlistId = 0;
            message->FindInt64("playlist", &playlistId);
            const char* name = nullptr;
            if (message->FindString("name", &name) == B_OK) {
                library.RenamePlaylist(playlistId, name);
                ReloadSidebar();
            } else {
                std::string current;
                {
                    Library::Locker locker(library);
                    if (const Playlist* p = library.PlaylistById(playlistId))
                        current = p->name;
                }
                BMessage* templ = new BMessage(kMsgRenamePlaylist);
                templ->AddInt64("playlist", playlistId);
                (new NameDialog(this, "Rename Playlist", "Name:", current.c_str(), templ, BMessenger(this)))->Show();
            }
            break;
        }
        case kMsgDeletePlaylist: {
            int64 playlistId = 0;
            message->FindInt64("playlist", &playlistId);
            std::string name;
            {
                Library::Locker locker(library);
                if (const Playlist* p = library.PlaylistById(playlistId))
                    name = p->name;
            }
            BString text;
            text << "Delete the playlist \"" << name.c_str() << "\"?";
            BAlert* alert = new BAlert("Delete Playlist", text.String(), "Cancel", "Delete", nullptr,
                B_WIDTH_AS_USUAL, B_WARNING_ALERT);
            alert->SetShortcut(0, B_ESCAPE);
            if (alert->Go() == 1) {
                library.DeletePlaylist(playlistId);
                bool shown = fSource == "playlist" && fPlaylistId == playlistId;
                ReloadSidebar();
                if (shown)
                    SelectSource("music", 0);
            }
            break;
        }
        case kMsgAddToPlaylist: {
            int64 playlistId = 0;
            message->FindInt64("playlist", &playlistId);
            std::vector<int64_t> tracks;
            int64 id;
            for (int32 i = 0; message->FindInt64("tracks", i, &id) == B_OK; i++)
                tracks.push_back(id);
            int32 position = -1;
            message->FindInt32("position", &position);
            if (playlistId && !tracks.empty()) {
                library.AddToPlaylist(playlistId, tracks, position);
                BString text;
                text << "Added " << (int)tracks.size() << (tracks.size() == 1 ? " song" : " songs") << " to the playlist";
                fStatus->SetTransient(text);
            }
            break;
        }
        case kMsgRemoveFromPlaylist: {
            int64 playlistId = 0;
            message->FindInt64("playlist", &playlistId);
            std::vector<int> positions;
            int32 position;
            for (int32 i = 0; message->FindInt32("positions", i, &position) == B_OK; i++)
                positions.push_back(position);
            if (playlistId && !positions.empty())
                library.RemoveFromPlaylist(playlistId, positions);
            break;
        }
        case kMsgMovePlaylistTracks: {
            int64 playlistId = 0;
            message->FindInt64("playlist", &playlistId);
            std::vector<int> positions;
            int32 position;
            for (int32 i = 0; message->FindInt32("positions", i, &position) == B_OK; i++)
                positions.push_back(position);
            int32 target = 0;
            message->FindInt32("target", &target);
            if (playlistId && !positions.empty())
                library.MoveInPlaylist(playlistId, positions, target);
            break;
        }
        case kMsgShowSettings:
            (new SettingsWindow(this))->Show();
            break;
        case kMsgRescan:
            be_app->PostMessage(message);
            break;
        case kMsgAbout: {
            BAlert* alert = new BAlert("About Amp",
                "Amp 0.3.5\n\nA native music player for Haiku with local libraries and MiniDisc (NetMD) writing.\n"
                "Icons from Font Awesome Free 6.7.2. Artwork from embedded tags, folder art, MusicBrainz/Cover Art Archive, TheAudioDB and Discogs.",
                "OK");
            alert->Go(nullptr);
            break;
        }
        // ---- notifications from the player and background workers
        case kMsgPlayerStateChanged:
            UpdateNowPlaying();
            fToolbar->SetProgress(player.PositionMs(), player.DurationMs());
            fMobileDisplay->SetProgress(player.PositionMs() * 1000, player.DurationMs() * 1000);
            break;
        case kMsgPlayerProgress: {
            int64 position = 0, duration = 0, track = 0;
            message->FindInt64("position", &position);
            message->FindInt64("duration", &duration);
            message->FindInt64("track", &track);
            if (track != fNowPlayingTrack || player.State() != fPlayerState)
                UpdateNowPlaying();
            if (fRoundShown && track == fNowPlayingTrack && fPlayerState != kStopped)
                fRound->SetProgress(position, duration);
            fMobileDisplay->SetProgress(position * 1000, duration * 1000);
            fToolbar->SetProgress(position, duration);
            break;
        }
        case kMsgPlayerError: {
            const char* error = nullptr;
            if (message->FindString("error", &error) == B_OK) {
                fStatus->SetTransient(error);
                fRound->Status(error);
            }
            UpdateNowPlaying();
            break;
        }
        case kMsgActivityExpired: {
            BString id = message->GetString("id", "");
            auto runner = fActivityRunners.find(id.String());
            if (runner != fActivityRunners.end()) {
                delete runner->second;
                fActivityRunners.erase(runner);
            }
            // a job that started again in the meantime stays
            const ToolbarView::Activity* activity = fToolbar->FindActivity(id.String());
            if (activity && activity->done)
                fToolbar->RemoveActivity(id.String());
            break;
        }
        case kMsgScanProgress: {
            const char* text = nullptr;
            bool done = false;
            message->FindString("text", &text);
            message->FindBool("done", &done);
            fStatus->SetTransient(text ? text : "", done ? 6 : 0);
            if (message->GetBool("scan", false)) {
                fRound->Status(done ? "" : text);
                LibraryScanProgress(text ? text : "", done, message->GetInt32("processed", 0),
                    message->GetInt32("total", 0));
            }
            break;
        }
        case kMsgLibraryChanged:
            // coalesce bursts of changes from the scanner
            if (system_time() - fLastReload > 700000) {
                ReloadSidebar();
                ReloadContent();
            } else if (!fLibraryDirty) {
                fLibraryDirty = true;
                BMessage reload(kMsgReloadNow);
                if (BMessageRunner::StartSending(BMessenger(this), &reload, 300000, 1) != B_OK)
                    PostMessage(&reload);
            }
            break;
        case kMsgReloadNow:
            if (fLibraryDirty) {
                ReloadSidebar();
                ReloadContent();
            }
            break;
        case kMsgArtReady:
            if (fRoundShown)
                fRound->ArtworkChanged(message->GetString("key", ""));
            fCover->Invalidate();
            UpdateMobileArtwork();
            fToolbar->ArtworkChanged();
            if (!fTrackList->IsHidden())
                fTrackList->RefreshArtwork();
            if (!fGrid->IsHidden())
                fGrid->RefreshArtwork(message->GetString("key", ""));
            if (!fArtists->IsHidden())
                fArtists->Refresh();
            break;
        case kMsgSelectionChanged:
            if (fSource == "artists")
                UpdateSummary(fArtists->TrackList()->Tracks());
            break;
        case B_REFS_RECEIVED:
        case B_SIMPLE_DATA:
            be_app->PostMessage(message);
            break;
        // ---- MiniDisc
        case kMsgMDState:
            MiniDiscChanged();
            break;
        case kMsgMDProgress:
            MiniDiscProgress(message);
            break;
        case kMsgMDFinished:
            MiniDiscFinished(message);
            break;
        case kMsgWriteToMiniDisc:
            StartMiniDiscWrite(message);
            break;
        case kMsgPrintLabel:
            OpenLabelWindow(message);
            break;
        case kMsgMDRetry:
            // "which": 1 writes the songs a failed write left, now or once the recorder is back
            fMDRetryPending = message->GetInt32("which", 0) == 1;
            if (fMDRetryPending)
                RetryMiniDiscWrite();
            break;
        case kMsgMDCancel: {
            MiniDiscManager& manager = App()->MiniDisc();
            if (!manager.Busy()) {
                if (fMDRetryPending) { // the ✕ on "Waiting to write…"
                    fMDRetryPending = false;
                    fToolbar->RemoveActivity("minidisc");
                }
                break;
            }
            manager.Cancel();
            if (const ToolbarView::Activity* shown = fToolbar->FindActivity("minidisc")) {
                ToolbarView::Activity status = *shown;
                status.cancelCommand = 0;
                status.detail = "Stopping after the current song…";
                fToolbar->SetActivity(status);
            }
            break;
        }
        case kMsgMDErase:
            ConfirmMiniDiscErase();
            break;
        case kMsgMDRefresh:
            App()->MiniDisc().Refresh(true);
            break;
        case kMsgMDClearStatus:
            delete fMDClearRunner;
            fMDClearRunner = nullptr;
            if (!App()->MiniDisc().Busy() && !fMDRetryPending)
                fToolbar->RemoveActivity("minidisc");
            break;
        default:
            BWindow::MessageReceived(message);
    }
}

} // namespace amp
