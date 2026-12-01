// TapeStream over a memory buffer
#ifndef MEM_TAPE_STREAM_H
#define MEM_TAPE_STREAM_H

#include "BlueSCSI_tape_records.h"
#include <string.h>
#include <vector>

class MemTapeStream : public TapeStream
{
public:
    std::vector<uint8_t> bytes;
    int reads = 0;
    int flushes = 0;

    MemTapeStream() {}
    explicit MemTapeStream(const std::vector<uint8_t> &b) : bytes(b) {}

    uint64_t size() override { return bytes.size(); }

    bool read(uint64_t pos, void *buf, size_t len) override
    {
        reads++;
        if (pos + len > bytes.size()) return false;
        memcpy(buf, bytes.data() + pos, len);
        return true;
    }

    bool write(uint64_t pos, const void *buf, size_t len) override
    {
        if (pos > bytes.size()) return false;
        if (pos + len > bytes.size()) bytes.resize(pos + len);
        memcpy(bytes.data() + pos, buf, len);
        return true;
    }

    bool truncate(uint64_t len) override
    {
        bytes.resize(len);
        return true;
    }

    void flush() override { flushes++; }
};

// Byte sequences of the image formats, built independently of the code
// under test
inline void appendLE32(std::vector<uint8_t> &v, uint32_t x)
{
    v.push_back(x); v.push_back(x >> 8); v.push_back(x >> 16); v.push_back(x >> 24);
}

inline void appendLE16(std::vector<uint8_t> &v, uint32_t x)
{
    v.push_back(x); v.push_back(x >> 8);
}

// Record data: byte i of record `tag` is tag + i
inline void appendData(std::vector<uint8_t> &v, uint32_t len, uint8_t tag)
{
    for (uint32_t i = 0; i < len; i++) v.push_back((uint8_t)(tag + i));
}

inline void tapRecord(std::vector<uint8_t> &v, uint32_t len, uint8_t tag, bool pad = true, uint32_t cls = 0)
{
    appendLE32(v, len | (cls << 28));
    appendData(v, len, tag);
    if (pad && (len & 1)) v.push_back(0);
    appendLE32(v, len | (cls << 28));
}

inline void tapFilemark(std::vector<uint8_t> &v) { appendLE32(v, 0); }

inline void tpcRecord(std::vector<uint8_t> &v, uint32_t len, uint8_t tag, bool pad = true)
{
    appendLE16(v, len);
    appendData(v, len, tag);
    if (pad && (len & 1)) v.push_back(0);
}

inline void tpcFilemark(std::vector<uint8_t> &v) { appendLE16(v, 0); }

#endif
