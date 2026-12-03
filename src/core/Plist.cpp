#include "Plist.h"
#include <cstring>

namespace amp {
namespace plist {

Value Value::Bool(bool value) { Value v; v.type = kBool; v.boolean = value; return v; }
Value Value::Int(int64_t value) { Value v; v.type = kInt; v.integer = value; return v; }
Value Value::Real(double value) { Value v; v.type = kReal; v.real = value; return v; }
Value Value::String(const std::string& value) { Value v; v.type = kString; v.bytes = value; return v; }
Value Value::Data(const std::string& value) { Value v; v.type = kData; v.bytes = value; return v; }
Value Value::Data(const uint8_t* data, size_t size)
{
    return Data(std::string(reinterpret_cast<const char*>(data), size));
}
Value Value::Array() { Value v; v.type = kArray; return v; }
Value Value::Dict() { Value v; v.type = kDict; return v; }

Value& Value::Set(const std::string& key, const Value& value)
{
    for (auto& entry : entries)
        if (entry.first == key) {
            entry.second = value;
            return *this;
        }
    entries.push_back({key, value});
    return *this;
}

const Value* Value::Get(const std::string& key) const
{
    for (const auto& entry : entries)
        if (entry.first == key)
            return &entry.second;
    return nullptr;
}

int64_t Value::IntAt(const std::string& key, int64_t fallback) const
{
    const Value* value = Get(key);
    if (!value)
        return fallback;
    if (value->type == kInt)
        return value->integer;
    if (value->type == kReal)
        return (int64_t)value->real;
    return fallback;
}

namespace {

// UTF-8 -> UTF-16 code units; false when the text is plain ASCII (no need)
bool ToUtf16(const std::string& text, std::vector<uint16_t>& out)
{
    bool ascii = true;
    for (unsigned char c : text)
        if (c >= 0x80)
            ascii = false;
    if (ascii)
        return false;
    for (size_t i = 0; i < text.size();) {
        unsigned char c = (unsigned char)text[i];
        uint32_t code = 0xFFFD;
        int length = 1;
        if (c < 0x80)
            code = c;
        else if ((c & 0xE0) == 0xC0 && i + 1 < text.size()) {
            code = (uint32_t)(c & 0x1F) << 6 | (text[i + 1] & 0x3F);
            length = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < text.size()) {
            code = (uint32_t)(c & 0x0F) << 12 | (uint32_t)(text[i + 1] & 0x3F) << 6 | (text[i + 2] & 0x3F);
            length = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < text.size()) {
            code = (uint32_t)(c & 0x07) << 18 | (uint32_t)(text[i + 1] & 0x3F) << 12
                | (uint32_t)(text[i + 2] & 0x3F) << 6 | (text[i + 3] & 0x3F);
            length = 4;
        }
        i += length;
        if (code >= 0x10000) {
            code -= 0x10000;
            out.push_back((uint16_t)(0xD800 | (code >> 10)));
            out.push_back((uint16_t)(0xDC00 | (code & 0x3FF)));
        } else
            out.push_back((uint16_t)code);
    }
    return true;
}

void AppendUtf8(std::string& out, uint32_t code)
{
    if (code < 0x80)
        out.push_back((char)code);
    else if (code < 0x800) {
        out.push_back((char)(0xC0 | (code >> 6)));
        out.push_back((char)(0x80 | (code & 0x3F)));
    } else if (code < 0x10000) {
        out.push_back((char)(0xE0 | (code >> 12)));
        out.push_back((char)(0x80 | ((code >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (code & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | (code >> 18)));
        out.push_back((char)(0x80 | ((code >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((code >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (code & 0x3F)));
    }
}

class Writer {
public:
    std::string Run(const Value& root)
    {
        // objects in a flat list, each container referring to its members by index
        Count(root);
        fRefSize = fCount < 256 ? 1 : (fCount < 65536 ? 2 : 4);
        fOut = "bplist00";
        fNext = 0;
        Emit(root);
        uint64_t tableOffset = fOut.size();
        int offsetSize = tableOffset < 256 ? 1 : (tableOffset < 65536 ? 2 : (tableOffset < (1ull << 32) ? 4 : 8));
        for (uint64_t offset : fOffsets)
            PutBE(offset, offsetSize);
        std::string trailer(6, '\0');
        trailer.push_back((char)offsetSize);
        trailer.push_back((char)fRefSize);
        fOut += trailer;
        PutBE(fOffsets.size(), 8);
        PutBE(0, 8);           // the root is object 0
        PutBE(tableOffset, 8);
        return fOut;
    }

private:
    void Count(const Value& value)
    {
        fCount++;
        if (value.type == Value::kArray)
            for (const Value& item : value.items)
                Count(item);
        else if (value.type == Value::kDict)
            for (const auto& entry : value.entries) {
                fCount++;
                Count(entry.second);
            }
    }

    void PutBE(uint64_t value, int size)
    {
        for (int i = size - 1; i >= 0; i--)
            fOut.push_back((char)(value >> (i * 8)));
    }

    void Marker(int kind, size_t length)
    {
        if (length < 15)
            fOut.push_back((char)(kind << 4 | (int)length));
        else {
            fOut.push_back((char)(kind << 4 | 0xF));
            WriteInt((int64_t)length);
        }
    }

    void WriteInt(int64_t value)
    {
        if (value >= 0 && value < 256) {
            fOut.push_back((char)0x10);
            PutBE((uint64_t)value, 1);
        } else if (value >= 0 && value < 65536) {
            fOut.push_back((char)0x11);
            PutBE((uint64_t)value, 2);
        } else if (value >= 0 && value < (1ll << 32)) {
            fOut.push_back((char)0x12);
            PutBE((uint64_t)value, 4);
        } else {
            fOut.push_back((char)0x13);
            PutBE((uint64_t)value, 8);
        }
    }

    // writes `value` as the next object; returns its index
    uint64_t Emit(const Value& value)
    {
        uint64_t index = fNext++;
        if (fOffsets.size() <= index)
            fOffsets.resize(index + 1);
        switch (value.type) {
            case Value::kArray: {
                // the members' indices are known before they are written: depth first
                std::vector<uint64_t> refs;
                uint64_t next = fNext;
                for (const Value& item : value.items) {
                    refs.push_back(next);
                    next += Size(item);
                }
                fOffsets[index] = fOut.size();
                Marker(0xA, value.items.size());
                for (uint64_t ref : refs)
                    PutBE(ref, fRefSize);
                for (const Value& item : value.items)
                    Emit(item);
                break;
            }
            case Value::kDict: {
                std::vector<uint64_t> keys, values;
                uint64_t next = fNext;
                for (const auto& entry : value.entries) {
                    keys.push_back(next);
                    next += 1;
                    values.push_back(next);
                    next += Size(entry.second);
                }
                fOffsets[index] = fOut.size();
                Marker(0xD, value.entries.size());
                for (uint64_t ref : keys)
                    PutBE(ref, fRefSize);
                for (uint64_t ref : values)
                    PutBE(ref, fRefSize);
                for (const auto& entry : value.entries) {
                    Emit(Value::String(entry.first));
                    Emit(entry.second);
                }
                break;
            }
            default:
                fOffsets[index] = fOut.size();
                WriteScalar(value);
                break;
        }
        return index;
    }

    uint64_t Size(const Value& value) const
    {
        uint64_t size = 1;
        if (value.type == Value::kArray)
            for (const Value& item : value.items)
                size += Size(item);
        else if (value.type == Value::kDict)
            for (const auto& entry : value.entries)
                size += 1 + Size(entry.second);
        return size;
    }

    void WriteScalar(const Value& value)
    {
        switch (value.type) {
            case Value::kNone:
                fOut.push_back((char)0x00);
                break;
            case Value::kBool:
                fOut.push_back((char)(value.boolean ? 0x09 : 0x08));
                break;
            case Value::kInt:
                WriteInt(value.integer);
                break;
            case Value::kReal: {
                fOut.push_back((char)0x23);
                uint64_t bits;
                memcpy(&bits, &value.real, 8);
                PutBE(bits, 8);
                break;
            }
            case Value::kData:
                Marker(0x4, value.bytes.size());
                fOut += value.bytes;
                break;
            case Value::kString: {
                std::vector<uint16_t> wide;
                if (ToUtf16(value.bytes, wide)) {
                    Marker(0x6, wide.size());
                    for (uint16_t unit : wide)
                        PutBE(unit, 2);
                } else {
                    Marker(0x5, value.bytes.size());
                    fOut += value.bytes;
                }
                break;
            }
            default:
                break;
        }
    }

    std::string fOut;
    std::vector<uint64_t> fOffsets;
    uint64_t fCount = 0;
    uint64_t fNext = 0;
    int fRefSize = 1;
};

class Reader {
public:
    explicit Reader(const std::string& data) : fData(data) {}

    bool Run(Value& root)
    {
        if (fData.size() < 40 || fData.compare(0, 8, "bplist00") != 0)
            return false;
        size_t trailer = fData.size() - 32;
        fOffsetSize = (uint8_t)fData[trailer + 6];
        fRefSize = (uint8_t)fData[trailer + 7];
        fCount = BE(trailer + 8, 8);
        uint64_t top = BE(trailer + 16, 8);
        fTable = BE(trailer + 24, 8);
        if (fOffsetSize < 1 || fOffsetSize > 8 || fRefSize < 1 || fRefSize > 8 || top >= fCount
            || fTable + fCount * fOffsetSize > trailer)
            return false;
        return Object(top, root, 0);
    }

private:
    uint64_t BE(size_t at, int size) const
    {
        uint64_t value = 0;
        for (int i = 0; i < size; i++)
            value = value << 8 | (uint8_t)fData[at + i];
        return value;
    }

    bool Length(size_t& at, int low, uint64_t& length) const
    {
        if (low != 0xF) {
            length = (uint64_t)low;
            return true;
        }
        if (at >= fData.size())
            return false;
        uint8_t marker = (uint8_t)fData[at];
        if ((marker & 0xF0) != 0x10)
            return false;
        int size = 1 << (marker & 0x0F);
        if (at + 1 + size > fData.size())
            return false;
        length = BE(at + 1, size);
        at += 1 + size;
        return true;
    }

    bool Object(uint64_t index, Value& value, int depth) const
    {
        if (index >= fCount || depth > 32)
            return false;
        size_t at = (size_t)BE((size_t)(fTable + index * fOffsetSize), fOffsetSize);
        if (at >= fData.size() - 32)
            return false;
        uint8_t marker = (uint8_t)fData[at++];
        int kind = marker >> 4, low = marker & 0x0F;
        uint64_t length = 0;
        switch (kind) {
            case 0x0:
                value = low == 0x9 ? Value::Bool(true) : (low == 0x8 ? Value::Bool(false) : Value());
                return true;
            case 0x1: {
                int size = 1 << low;
                if (at + size > fData.size())
                    return false;
                value = Value::Int((int64_t)BE(at, size));
                return true;
            }
            case 0x2: {
                int size = 1 << low;
                if (at + size > fData.size())
                    return false;
                uint64_t bits = BE(at, size);
                if (size == 4) {
                    uint32_t small = (uint32_t)bits;
                    float f;
                    memcpy(&f, &small, 4);
                    value = Value::Real(f);
                } else {
                    double d;
                    memcpy(&d, &bits, 8);
                    value = Value::Real(d);
                }
                return true;
            }
            case 0x3:  // a date: seconds since 2001, as a real
                value = Value::Real(0);
                return true;
            case 0x4:
            case 0x5:
                if (!Length(at, low, length) || at + length > fData.size())
                    return false;
                value = kind == 0x4 ? Value::Data(fData.substr(at, length)) : Value::String(fData.substr(at, length));
                return true;
            case 0x6: {
                if (!Length(at, low, length) || at + length * 2 > fData.size())
                    return false;
                std::string text;
                for (uint64_t i = 0; i < length; i++) {
                    uint32_t code = (uint32_t)BE(at + i * 2, 2);
                    if (code >= 0xD800 && code < 0xDC00 && i + 1 < length) {
                        uint32_t low16 = (uint32_t)BE(at + (i + 1) * 2, 2);
                        code = 0x10000 + ((code - 0xD800) << 10) + (low16 - 0xDC00);
                        i++;
                    }
                    AppendUtf8(text, code);
                }
                value = Value::String(text);
                return true;
            }
            case 0x8:  // a UID
                value = Value::Int((int64_t)BE(at, low + 1));
                return true;
            case 0xA:
            case 0xD: {
                if (!Length(at, low, length))
                    return false;
                uint64_t refs = kind == 0xD ? length * 2 : length;
                if (at + refs * fRefSize > fData.size())
                    return false;
                value = kind == 0xA ? Value::Array() : Value::Dict();
                for (uint64_t i = 0; i < length; i++) {
                    if (kind == 0xA) {
                        Value item;
                        if (!Object(BE(at + i * fRefSize, fRefSize), item, depth + 1))
                            return false;
                        value.items.push_back(item);
                    } else {
                        Value key, item;
                        if (!Object(BE(at + i * fRefSize, fRefSize), key, depth + 1)
                            || !Object(BE(at + (length + i) * fRefSize, fRefSize), item, depth + 1))
                            return false;
                        value.entries.push_back({key.bytes, item});
                    }
                }
                return true;
            }
            default:
                value = Value();
                return true;
        }
    }

    const std::string& fData;
    int fOffsetSize = 1, fRefSize = 1;
    uint64_t fCount = 0, fTable = 0;
};

} // namespace

std::string Write(const Value& root)
{
    return Writer().Run(root);
}

bool Read(const std::string& data, Value& root)
{
    return Reader(data).Run(root);
}

} // namespace plist
} // namespace amp
