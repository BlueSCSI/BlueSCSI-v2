/* Record-structured tape image formats
 *
 * Copyright (c) 2026 Hans Hübner
 *
 * This file is licensed under the GPL version 3 or any later version.
 *
 * https://www.gnu.org/licenses/gpl-3.0.html
 * ----
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "BlueSCSI_tape_records.h"
#include <string.h>
#include <ctype.h>

#define TAP_EOM        0xFFFFFFFFu
#define TAP_ERASE_GAP  0xFFFEFFFFu
#define TAP_CLASS_GOOD 0x0u
#define TAP_CLASS_BAD  0x8u
#define TAP_LENGTH_MASK 0x0FFFFFFFu
#define TPC_EOM        0xFFFFu

// A SCSI READ or WRITE command transfers at most 24 bits worth of bytes
#define SCSI_MAX_TRANSFER 0xFFFFFFu

// Objects examined from the beginning of an image to recognize its format
#define DETECT_OBJECTS 32

// Filemarks accepted in front of the first record when recognizing a format;
// a raw image starting with zero bytes would otherwise read as filemarks
#define DETECT_LEADING_FILEMARKS 3

static uint32_t getLE32(const uint8_t *b)
{
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static void putLE32(uint8_t *b, uint32_t v)
{
    b[0] = v; b[1] = v >> 8; b[2] = v >> 16; b[3] = v >> 24;
}

void TapeRecordImage::init(TapeImageFormat format, bool pad, uint64_t capacity_bytes)
{
    m_format = format;
    m_pad = pad;
    m_capacity = capacity_bytes;
    m_checkpoints[0].pos = 0;
    m_checkpoints[0].block = 0;
    m_checkpoint_count = 1;
    m_checkpoint_interval = 16;
    newGeneration();
    rewind();
}

void TapeRecordImage::rewind()
{
    m_head = 0;
    m_block = 0;
}

uint32_t TapeRecordImage::maxRecordLength() const
{
    return m_format == TAPE_FORMAT_TPC ? TPC_EOM - 1 : SCSI_MAX_TRANSFER;
}

TapeStatus TapeRecordImage::parseForward(TapeStream &s, uint64_t pos, TapeRecord &rec, uint64_t *start, uint64_t *end)
{
    uint64_t size = s.size();
    if (m_format == TAPE_FORMAT_TPC)
    {
        if (pos >= size) return TAPE_EOD;
        if (pos + 2 > size) return TAPE_MEDIUM_ERROR;
        uint8_t b[2];
        if (!s.read(pos, b, 2)) return TAPE_IO_ERROR;
        uint32_t len = b[0] | (b[1] << 8);
        *start = pos;
        if (len == TPC_EOM) return TAPE_EOD;
        if (len == 0)
        {
            *end = pos + 2;
            return TAPE_FILEMARK;
        }
        if (pos + 2 + len > size) return TAPE_MEDIUM_ERROR;
        rec.length = len;
        rec.data_pos = pos + 2;
        rec.bad = false;
        // The padding byte of a last record may be missing from the file.
        *end = pos + 2 + paddedLength(len);
        if (*end > size) *end = size;
        return TAPE_OK;
    }

    for (;;)
    {
        if (pos >= size) return TAPE_EOD;
        if (pos + 4 > size) return TAPE_MEDIUM_ERROR;
        uint8_t b[4];
        if (!s.read(pos, b, 4)) return TAPE_IO_ERROR;
        uint32_t marker = getLE32(b);
        if (marker == TAP_ERASE_GAP)
        {
            pos += 4;
            continue;
        }
        *start = pos;
        if (marker == TAP_EOM) return TAPE_EOD;
        if (marker == 0)
        {
            *end = pos + 4;
            return TAPE_FILEMARK;
        }
        uint32_t cls = marker >> 28;
        if (cls != TAP_CLASS_GOOD && cls != TAP_CLASS_BAD) return TAPE_MEDIUM_ERROR;
        uint32_t len = marker & TAP_LENGTH_MASK;
        uint64_t record_end = pos + 4 + paddedLength(len) + 4;
        if (record_end > size) return TAPE_MEDIUM_ERROR;
        if (!s.read(record_end - 4, b, 4)) return TAPE_IO_ERROR;
        if (getLE32(b) != marker) return TAPE_MEDIUM_ERROR;
        rec.length = len;
        rec.data_pos = pos + 4;
        rec.bad = cls == TAP_CLASS_BAD;
        *end = record_end;
        return TAPE_OK;
    }
}

TapeStatus TapeRecordImage::parseBackward(TapeStream &s, uint64_t pos, TapeRecord &rec, uint64_t *start)
{
    // Only TAP records carry their length behind the data.
    for (;;)
    {
        if (pos == 0) return TAPE_BOT;
        if (pos < 4) return TAPE_MEDIUM_ERROR;
        uint8_t b[4];
        if (!s.read(pos - 4, b, 4)) return TAPE_IO_ERROR;
        uint32_t marker = getLE32(b);
        if (marker == TAP_ERASE_GAP)
        {
            pos -= 4;
            continue;
        }
        if (marker == 0)
        {
            *start = pos - 4;
            return TAPE_FILEMARK;
        }
        uint32_t cls = marker >> 28;
        if (cls != TAP_CLASS_GOOD && cls != TAP_CLASS_BAD) return TAPE_MEDIUM_ERROR;
        uint32_t len = marker & TAP_LENGTH_MASK;
        uint64_t framed = 4 + paddedLength(len) + 4;
        if (framed > pos) return TAPE_MEDIUM_ERROR;
        uint64_t record_start = pos - framed;
        if (!s.read(record_start, b, 4)) return TAPE_IO_ERROR;
        if (getLE32(b) != marker) return TAPE_MEDIUM_ERROR;
        rec.length = len;
        rec.data_pos = record_start + 4;
        rec.bad = cls == TAP_CLASS_BAD;
        *start = record_start;
        return TAPE_OK;
    }
}

// Remember the head position as a known object boundary when it lies far
// enough behind the last one. A full table keeps every second entry and
// doubles the spacing, so the table covers any tape length.
void TapeRecordImage::noteBoundary()
{
    Checkpoint &last = m_checkpoints[m_checkpoint_count - 1];
    if (m_head <= last.pos || m_block < last.block + m_checkpoint_interval)
    {
        return;
    }
    if (m_checkpoint_count == TAPE_RECORD_CHECKPOINTS)
    {
        for (uint16_t i = 1; i < TAPE_RECORD_CHECKPOINTS / 2; i++)
        {
            m_checkpoints[i] = m_checkpoints[2 * i];
        }
        m_checkpoint_count = TAPE_RECORD_CHECKPOINTS / 2;
        m_checkpoint_interval *= 2;
    }
    m_checkpoints[m_checkpoint_count].pos = m_head;
    m_checkpoints[m_checkpoint_count].block = m_block;
    m_checkpoint_count++;
}

// Where recently passed objects of a TPC image begin, by block number. A
// TPC record carries no length behind its data, so this is what lets the
// head move back over records it has just passed without rescanning. The
// cache is shared by all tapes; an entry belongs to the tape and generation
// that stored it, and a tape starts a new generation whenever its image is
// cut, which moves the objects behind the cut.
#define TAPE_BOUNDARY_CACHE 64

struct TapeBoundary
{
    const TapeRecordImage *owner;
    uint32_t generation;
    uint32_t block;
    uint64_t pos;
};

static TapeBoundary g_boundaries[TAPE_BOUNDARY_CACHE];
static uint32_t g_boundary_generation;

void TapeRecordImage::cacheBoundary(uint64_t pos, uint32_t block)
{
    if (m_format != TAPE_FORMAT_TPC) return;
    TapeBoundary &b = g_boundaries[block % TAPE_BOUNDARY_CACHE];
    b.owner = this;
    b.generation = m_generation;
    b.block = block;
    b.pos = pos;
}

bool TapeRecordImage::cachedBoundary(uint32_t block, uint64_t *pos) const
{
    const TapeBoundary &b = g_boundaries[block % TAPE_BOUNDARY_CACHE];
    if (b.owner != this || b.generation != m_generation || b.block != block) return false;
    *pos = b.pos;
    return true;
}

void TapeRecordImage::newGeneration()
{
    m_generation = ++g_boundary_generation;
}

TapeStatus TapeRecordImage::next(TapeStream &s, TapeRecord &rec)
{
    uint64_t start, end;
    TapeStatus st = parseForward(s, m_head, rec, &start, &end);
    if (st == TAPE_OK || st == TAPE_FILEMARK)
    {
        cacheBoundary(start, m_block);
        m_head = end;
        m_block++;
        noteBoundary();
    }
    return st;
}

TapeStatus TapeRecordImage::previous(TapeStream &s, TapeRecord &rec)
{
    if (m_head == 0)
    {
        return TAPE_BOT;
    }

    uint64_t start;
    TapeStatus st;
    if (m_format == TAPE_FORMAT_TAP)
    {
        st = parseBackward(s, m_head, rec, &start);
    }
    else
    {
        // Parse the object in front of the head from where it begins: known
        // from the boundary cache, or found by scanning forward from the
        // closest checkpoint in front of the head.
        uint64_t pos;
        uint32_t block;
        if (cachedBoundary(m_block - 1, &pos))
        {
            block = m_block - 1;
        }
        else
        {
            uint16_t i = m_checkpoint_count - 1;
            while (m_checkpoints[i].pos >= m_head)
            {
                i--;
            }
            pos = m_checkpoints[i].pos;
            block = m_checkpoints[i].block;
        }
        for (;;)
        {
            uint64_t end;
            st = parseForward(s, pos, rec, &start, &end);
            if (st != TAPE_OK && st != TAPE_FILEMARK)
            {
                return (st == TAPE_IO_ERROR) ? st : TAPE_MEDIUM_ERROR;
            }
            cacheBoundary(start, block);
            if (end == m_head) break;
            if (end > m_head) return TAPE_MEDIUM_ERROR;
            pos = end;
            block++;
        }
    }

    if (st == TAPE_OK || st == TAPE_FILEMARK)
    {
        m_head = start;
        m_block--;
    }
    return st;
}

// Make the head the end of the image, after checking that `needed` more
// bytes fit within the capacity
TapeStatus TapeRecordImage::cutAtHead(TapeStream &s, uint64_t needed)
{
    if (!fits(needed))
    {
        return TAPE_FULL;
    }
    if (s.size() != m_head && !s.truncate(m_head))
    {
        return TAPE_IO_ERROR;
    }
    while (m_checkpoint_count > 1 && m_checkpoints[m_checkpoint_count - 1].pos > m_head)
    {
        m_checkpoint_count--;
    }
    newGeneration();
    return TAPE_OK;
}

TapeStatus TapeRecordImage::beginRecord(TapeStream &s, uint32_t len, uint64_t *data_pos)
{
    if (len == 0 || len > maxRecordLength())
    {
        return TAPE_TOO_LONG;
    }
    TapeStatus st = cutAtHead(s, footprint(len));
    if (st != TAPE_OK)
    {
        return st;
    }
    uint8_t b[4];
    putLE32(b, len);
    if (!s.write(m_head, b, headerSize()))
    {
        return TAPE_IO_ERROR;
    }
    *data_pos = m_head + headerSize();
    return TAPE_OK;
}

TapeStatus TapeRecordImage::endRecord(TapeStream &s, uint32_t len)
{
    uint8_t b[5];
    size_t n = 0;
    if (paddedLength(len) != len)
    {
        b[n++] = 0;
    }
    if (trailerSize() != 0)
    {
        putLE32(b + n, len);
        n += 4;
    }
    if (n != 0 && !s.write(m_head + headerSize() + len, b, n))
    {
        return TAPE_IO_ERROR;
    }
    cacheBoundary(m_head, m_block);
    m_head += footprint(len);
    m_block++;
    noteBoundary();
    return TAPE_OK;
}

TapeStatus TapeRecordImage::writeFilemark(TapeStream &s)
{
    TapeStatus st = cutAtHead(s, footprint(0));
    if (st != TAPE_OK)
    {
        return st;
    }
    static const uint8_t zero[4] = {0, 0, 0, 0};
    if (!s.write(m_head, zero, headerSize()))
    {
        return TAPE_IO_ERROR;
    }
    cacheBoundary(m_head, m_block);
    m_head += headerSize();
    m_block++;
    noteBoundary();
    return TAPE_OK;
}

TapeStatus TapeRecordImage::erase(TapeStream &s)
{
    return cutAtHead(s, 0);
}

TapeStatus TapeRecordImage::spaceRecords(TapeStream &s, int32_t count, uint32_t *residual)
{
    TapeRecord rec;
    uint32_t n = (count < 0) ? (uint32_t)(-(int64_t)count) : (uint32_t)count;
    *residual = 0;
    for (uint32_t done = 0; done < n; done++)
    {
        TapeStatus st = (count > 0) ? next(s, rec) : previous(s, rec);
        if (st != TAPE_OK)
        {
            *residual = n - done;
            return st;
        }
    }
    return TAPE_OK;
}

TapeStatus TapeRecordImage::spaceFilemarks(TapeStream &s, int32_t count, uint32_t *residual)
{
    TapeRecord rec;
    uint32_t n = (count < 0) ? (uint32_t)(-(int64_t)count) : (uint32_t)count;
    uint32_t done = 0;
    *residual = 0;
    while (done < n)
    {
        TapeStatus st = (count > 0) ? next(s, rec) : previous(s, rec);
        if (st == TAPE_FILEMARK)
        {
            done++;
        }
        else if (st != TAPE_OK)
        {
            *residual = n - done;
            return st;
        }
    }
    return TAPE_OK;
}

TapeStatus TapeRecordImage::spaceToEOD(TapeStream &s)
{
    TapeRecord rec;
    for (;;)
    {
        TapeStatus st = next(s, rec);
        if (st == TAPE_EOD) return TAPE_OK;
        if (st != TAPE_OK && st != TAPE_FILEMARK) return st;
    }
}

TapeStatus TapeRecordImage::locate(TapeStream &s, uint32_t block)
{
    // Start from the closest known boundary in front of the target when it
    // is nearer than the head.
    for (int i = m_checkpoint_count - 1; i >= 0; i--)
    {
        const Checkpoint &c = m_checkpoints[i];
        if (c.block <= block)
        {
            if (block < m_block || c.block > m_block)
            {
                m_head = c.pos;
                m_block = c.block;
            }
            break;
        }
    }

    TapeRecord rec;
    while (m_block < block)
    {
        TapeStatus st = next(s, rec);
        if (st != TAPE_OK && st != TAPE_FILEMARK) return st;
    }
    return TAPE_OK;
}

// True when the image reads as a tape of the given format: its first
// objects parse, and it holds a data record or ends after a few filemarks.
static bool tapeFormatFits(TapeStream &s, TapeImageFormat format, bool pad)
{
    TapeRecordImage t;
    t.init(format, pad, 0);
    uint32_t records = 0;
    uint32_t filemarks = 0;
    for (uint32_t i = 0; i < DETECT_OBJECTS; i++)
    {
        TapeRecord rec;
        TapeStatus st = t.next(s, rec);
        if (st == TAPE_OK)
        {
            records++;
        }
        else if (st == TAPE_FILEMARK)
        {
            if (records == 0 && ++filemarks > DETECT_LEADING_FILEMARKS) return false;
        }
        else if (st == TAPE_EOD)
        {
            return i > 0;
        }
        else
        {
            return false;
        }
    }
    return records > 0;
}

static bool hasExtension(const char *filename, const char *ext)
{
    const char *dot = strrchr(filename, '.');
    if (!dot) return false;
    dot++;
    while (*dot && *ext)
    {
        if (tolower((unsigned char)*dot) != *ext) return false;
        dot++;
        ext++;
    }
    return *dot == '\0' && *ext == '\0';
}

TapeImageFormat TapeRecordImage::detect(TapeStream &s, const char *filename, bool *pad)
{
    bool is_tap = hasExtension(filename, "tap");
    bool is_tpc = hasExtension(filename, "tpc");
    *pad = true;

    if (s.size() == 0)
    {
        if (is_tap) return TAPE_FORMAT_TAP;
        if (is_tpc) return TAPE_FORMAT_TPC;
        return TAPE_FORMAT_RAW;
    }

    // SIMH TAP records frame their data with the length on both sides, so
    // a raw image does not pass for one by accident.
    if (tapeFormatFits(s, TAPE_FORMAT_TAP, true)) return TAPE_FORMAT_TAP;
    if (tapeFormatFits(s, TAPE_FORMAT_TAP, false))
    {
        *pad = false;
        return TAPE_FORMAT_TAP;
    }

    // Any 16-bit value is a plausible TPC length, so only the name marks a
    // TPC image.
    if (is_tpc)
    {
        if (tapeFormatFits(s, TAPE_FORMAT_TPC, true)) return TAPE_FORMAT_TPC;
        if (tapeFormatFits(s, TAPE_FORMAT_TPC, false))
        {
            *pad = false;
            return TAPE_FORMAT_TPC;
        }
    }
    return TAPE_FORMAT_RAW;
}
