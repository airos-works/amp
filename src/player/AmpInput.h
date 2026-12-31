// A seekable Media Kit input backed by the sending Amp's HTTP byte ranges.
#pragma once
#include "core/AmpPeer.h"
#include <DataIO.h>
#include <atomic>
#include <mutex>

namespace amp {

class AmpInput : public BPositionIO {
public:
    explicit AmpInput(const peer::Stream& stream);
    ssize_t ReadAt(off_t position, void* buffer, size_t size) override;
    ssize_t WriteAt(off_t, const void*, size_t) override { return B_NOT_ALLOWED; }
    off_t Position() const override { return fPosition; }
    off_t Seek(off_t offset, uint32 mode) override;
    status_t GetSize(off_t* size) const override;
    bool Failed() const { return fFailed; }

private:
    std::string fUrl;
    off_t fSize;
    off_t fPosition = 0;
    off_t fOffset = 0;
    std::string fBuffer;
    std::mutex fMutex;
    std::atomic<bool> fFailed{false};
};

} // namespace amp
