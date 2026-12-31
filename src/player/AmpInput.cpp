#include "AmpInput.h"
#include "core/Http.h"
#include <algorithm>
#include <cstring>

namespace amp {

AmpInput::AmpInput(const peer::Stream& stream)
    : fUrl(stream.Base() + stream.audio), fSize(stream.track.sizeBytes)
{
}

ssize_t AmpInput::ReadAt(off_t position, void* buffer, size_t size)
{
    if (position < 0)
        return B_BAD_VALUE;
    std::lock_guard<std::mutex> lock(fMutex);
    size_t copied = 0;
    while (copied < size && position < fSize) {
        if (position < fOffset || position >= fOffset + (off_t)fBuffer.size()) {
            if (fFailed)
                return B_IO_ERROR;
            size_t count = std::min<off_t>(512 * 1024, fSize - position);
            std::string range = "Range: bytes=" + std::to_string(position) + "-"
                + std::to_string(position + count - 1);
            auto r = Http::Peer(fUrl, {range}, false, count);
            if (r.status != 206 || !r.error.empty() || r.body.size() != count) {
                fFailed = true;
                return B_IO_ERROR;
            }
            fOffset = position;
            fBuffer.swap(r.body);
        }
        size_t offset = position - fOffset;
        size_t count = std::min(size - copied, fBuffer.size() - offset);
        memcpy((char*)buffer + copied, fBuffer.data() + offset, count);
        position += count;
        copied += count;
    }
    return copied;
}

off_t AmpInput::Seek(off_t offset, uint32 mode)
{
    if (mode != SEEK_CUR && mode != SEEK_SET && mode != SEEK_END)
        return B_BAD_VALUE;
    off_t base = mode == SEEK_SET ? 0 : mode == SEEK_END ? fSize : fPosition;
    if (offset < -base || offset > INT64_MAX - base)
        return B_BAD_VALUE;
    return fPosition = base + offset;
}

status_t AmpInput::GetSize(off_t* size) const
{
    *size = fSize;
    return B_OK;
}

} // namespace amp
