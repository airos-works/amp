#pragma once
#include "core/Model.h"
#include "player/Messages.h"
#include <String.h>
#include <View.h>

namespace amp {

class RoundView : public BView {
public:
    RoundView();
    void SetTrack(const BString& title, const BString& artist, const BString& album,
        const ArtRequest& art, PlayerState state);
    void SetProgress(int64 position, int64 duration);
    void Status(const char* text);
    void ArtworkChanged(const char* key);
    void Draw(BRect update) override;
    void MouseDown(BPoint point) override;
    void MouseMoved(BPoint point, uint32 transit, const BMessage* drag) override;
    void MouseUp(BPoint point) override;
    void KeyDown(const char* bytes, int32 length) override;
    void Reset();

private:
    enum Button { None, Previous, Play, Next, Progress, Remote, Enable, Done, Desktop, Scan };
    float ScaleFactor() const;
    BRect Box(float x, float y, float width, float height) const;
    BRect Target(Button button) const;
    Button Hit(BPoint point) const;
    void Label(BString text, BRect box, float size, bool bold, rgb_color color);
    void Pill(Button button, const char* label, bool primary = false);
    void DrawRemote();
    void DrawTitle();
    void Scrub(BPoint point);

    BString fTitle, fArtist, fAlbum, fStatus;
    ArtRequest fArt;
    PlayerState fState = kStopped;
    int64 fPosition = 0, fDuration = 0, fSeek = 0;
    Button fPressed = None;
    bool fRemote = false;
    std::string fAddress, fError;
};

} // namespace amp
